// BTSampler.cpp - Vellum "BT Sampler" for Akai MPC Standalone Hardware.
//
// Signal flow:
//   Phone -> BlueZ A2DP worker -> SBC decoder -> jitter buffer and drift correction
//   Live audio -> monitor and three-band EQ; independently -> stereo RAM history
//   History -> audition, practice loop or full-buffer WAV
//   Grab -> sample bank (up to 32s) -> Sample FX and slicer -> pads or WAV/XPM
//   Monitor + auditions + pad voices -> master and limiter -> stereo output
//
// Notes:
//   - Set MPC Pad Perform -> Custom -> Edit Note Map -> CHROMATIC C1 so pads A01..D16
//     send sequential MIDI notes 36..99 across all banks.
//   - Uses Google libsbc (Apache-2.0) for A2DP SBC decoding; see README.md.

#include "mpc_plugin.h"
#include "dsp/adsr.h"
#include "dsp/biquad.h"
#include "dsp/math.h"
#include "dsp/practice_drums.h"
#include "dsp/practice_trainer.h"
#include "dsp/smoother.h"
#include "dsp/stem_focus.h"
#include "dsp/svf.h"
#include "dsp/time_stretch.h"

#include "bt_a2dp.h"
#include "bpm_detector.h"
#include "sample_fx.h"
#include "slicer.h"
#include "wav_export.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

static constexpr int kMaxSlices = bts::kMaxSlices;
static constexpr int kMaxVoices = 8;
static constexpr int kMaxGrabSeconds = 32;

// 10 minutes on 64-bit targets; 4 minutes on 32-bit ARM
#if defined(__arm__) && !defined(__aarch64__)
static constexpr int kHistorySeconds = 240;
#else
static constexpr int kHistorySeconds = 600;
#endif

static constexpr int kBaseMidiNote = 36; // C1 (MPC Pad A01 under Chromatic C1)

using SliceDef   = bts::SliceDef;
using SliceTable = bts::SliceTable;

struct AtomicSliceEdit
{
    std::atomic<float> startNorm{-1.0f}; // < 0 = use auto slice table; >= 0 = custom 0..1 across WAV
    std::atomic<float> endNorm{-1.0f};
    std::atomic<float> pitchSemis{0.0f};
    std::atomic<float> levelDb{0.0f};
    std::atomic<bool>  reverse{false};
    std::atomic<bool>  loop{false};

    void reset()
    {
        startNorm.store(-1.0f, std::memory_order_relaxed);
        endNorm.store(-1.0f, std::memory_order_relaxed);
        pitchSemis.store(0.0f, std::memory_order_relaxed);
        levelDb.store(0.0f, std::memory_order_relaxed);
        reverse.store(false, std::memory_order_relaxed);
        loop.store(false, std::memory_order_relaxed);
    }
};

struct SampleBank
{
    std::vector<int16_t> interleaved; // L, R interleaved
    uint32_t numFrames = 0;
    uint32_t sampleRate = 44100;
    bool isUserCapture = false;
};

inline int16_t floatToInt16(float x)
{
    x = mpc::clamp(x, -1.0f, 1.0f);
    return (int16_t)std::lrint(x * 32767.0f);
}

inline float dbToLin(float db)
{
    if (db <= -59.9f) return 0.0f;
    return std::pow(10.0f, db / 20.0f);
}

inline float softLimit(float x)
{
    const float ax = std::fabs(x);
    if (ax <= 0.92f) return x;
    return (x > 0.0f ? 1.0f : -1.0f) * (0.92f + 0.08f * mpc::dsp::fastTanh((ax - 0.92f) * 12.5f));
}

// ---------------------------------------------------------------------------
// Sampler Voice (runs entirely on the audio thread)
// ---------------------------------------------------------------------------
struct SamplerVoice
{
    bool active = false;
    bool choking = false;
    int  midiNote = -1;
    int  bankIdx = 0;
    uint32_t sliceStart = 0;
    uint32_t sliceEnd = 0;
    double playPos = 0.0;
    double baseRatio = 1.0;
    float  velocity = 1.0f;
    float  sliceGain = 1.0f;
    float  chokeGain = 1.0f;
    float  tapeSpeed = 1.0f;
    bool   reverse = false;
    bool   loopSlice = false;
    bool   gateMode = false;

    // Stutter state
    double stutterAnchor = 0.0;
    double stutterCounter = 0.0;
    int    stutterRepeats = 0;
    bool   stutterActive = false;
    bool   noteHeld = false;

    // Lo-Fi sample & hold state
    float holdL = 0.0f, holdR = 0.0f;
    float srPhase = 0.0f;

    // Anti-click boundary fade
    uint32_t ageSamples = 0;

    mpc::dsp::ADSR env;
    // 36 dB/oct LP filter (3 cascaded 12 dB SVFs per channel)
    mpc::dsp::SVF fltL1, fltL2, fltL3;
    mpc::dsp::SVF fltR1, fltR2, fltR3;

    void prepare(double sr)
    {
        env.setSampleRate(sr);
        fltL1.setSampleRate(sr); fltL2.setSampleRate(sr); fltL3.setSampleRate(sr);
        fltR1.setSampleRate(sr); fltR2.setSampleRate(sr); fltR3.setSampleRate(sr);
    }

    void reset()
    {
        active = false;
        choking = false;
        midiNote = -1;
        chokeGain = 1.0f;
        sliceGain = 1.0f;
        tapeSpeed = 1.0f;
        loopSlice = false;
        stutterActive = false;
        stutterRepeats = 0;
        noteHeld = false;
        holdL = holdR = 0.0f;
        srPhase = 0.0f;
        ageSamples = 0;
        env.reset();
        fltL1.reset(); fltL2.reset(); fltL3.reset();
        fltR1.reset(); fltR2.reset(); fltR3.reset();
    }
};

// ---------------------------------------------------------------------------
// Main Plugin Class
// ---------------------------------------------------------------------------
class BTSampler : public mpc::Plugin
{
#ifdef BTS_OFFLINE_TEST
    friend struct bts::SamplerFixture;
#endif
public:
    BTSampler() : mpc::Plugin(makeInfo())
    {
        // --- Page 1: SPEAKER (Live Bluetooth Speaker & Pairing) ---
        // Param 0: Master Volume (harmless on host load nudge!)
        pMaster_    = addParam(mpc::floatParam("master",     "Master",     -60.0f,  6.0f,   0.0f, "dB", 1));
        pBtLevel_   = addParam(mpc::floatParam("bt_level",   "BT Level",   -60.0f,  6.0f,   0.0f, "dB", 1));
        pBass_      = addParam(mpc::floatParam("bass",       "Bass",       -12.0f, 12.0f,   0.0f, "dB", 1));
        pTreble_    = addParam(mpc::floatParam("treble",     "Treble",     -12.0f, 12.0f,   0.0f, "dB", 1));

        { auto p = mpc::boolParam("bt_active", "BT Active", true); p.automatable = false; p.preserveOnProgramChange = true; pBtActive_ = addParam(p); }
        { auto p = mpc::boolParam("pair_mode", "Pair Mode", false); p.automatable = false; p.preserveOnProgramChange = true; pPairMode_ = addParam(p); }
        { auto p = mpc::boolParam("bt_play",   "Play/Pause", false); p.preserveOnProgramChange = true; pBtPlay_ = addParam(p); }
        { auto p = mpc::boolParam("bt_next",   "Next Track", false); p.preserveOnProgramChange = true; pBtNext_ = addParam(p); }

        pPadLevel_  = addParam(mpc::floatParam("pad_level",  "Pad Level",  -60.0f,  6.0f,   0.0f, "dB", 1));
        { auto p = mpc::intParam("bt_status",  "BT Status",  0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pBtStatus_ = addParam(p); }
        { auto p = mpc::intParam("hist_info",  "History",    0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pHistInfo_ = addParam(p); }
        pMonMode_   = addParam(mpc::choiceParam("mon_mode",  "Mon Mode",   { "Always", "Duck", "Mute" }, 1));

        // --- Page 2: CAPTURE (RAM Buffer, Grab, Auto-Slice, WAV+XPM Export) ---
        pGrabBars_  = addParam(mpc::choiceParam("grab_bars", "Grab Bars",  { "1 Bar", "2 Bars", "4 Bars", "8 Bars", "16 Bars" }, 2));
        pLookback_  = addParam(mpc::floatParam("lookback",   "Lookback",   0.0f, (float)kHistorySeconds, 0.0f, "s", 1, 0.5f));
        { auto p = mpc::boolParam("grab_now",  "Grab Now",   false); p.preserveOnProgramChange = true; pGrabNow_ = addParam(p); }
        { auto p = mpc::boolParam("export_kit","Export Kit", false); p.preserveOnProgramChange = true; pExportKit_ = addParam(p); }

        pSliceMode_ = addParam(mpc::choiceParam("slice_mode","Slice Mode", { "Grid", "Auto", "Keys" }, 0));
        pSlices_    = addParam(mpc::choiceParam("slices",    "Slices",     { "8", "16", "32", "64" }, 1));
        pSense_     = addParam(mpc::floatParam("sense",      "Sense",      0.0f, 100.0f, 50.0f, "%", 0));
        pFlipPads_  = addParam(mpc::boolParam("flip_pads",   "Flip Pads",  false));

        pPlayMode_  = addParam(mpc::choiceParam("play_mode", "Play Mode",  { "Choke", "Poly", "Gate" }, 0));
        pStartTrim_ = addParam(mpc::floatParam("start_trim", "Start",      0.0f,  90.0f,  0.0f, "%", 1));
        pEndTrim_   = addParam(mpc::floatParam("end_trim",   "End",       10.0f, 100.0f, 100.0f, "%", 1));
        pReverse_   = addParam(mpc::boolParam("reverse",     "Reverse",    false));

        // --- Page 3: SAMPLE (Whole-Sample Pitch, 36 dB Filter, Envelope, FX) ---
        pPitch_     = addParam(mpc::floatParam("pitch",      "Sample Pitch", -24.0f, 24.0f,  0.0f, "st", 1));
        pFine_      = addParam(mpc::floatParam("fine",       "Sample Fine", -100.0f, 100.0f, 0.0f, "ct", 0));
        pCutoff_    = addParam(mpc::logParam("cutoff",       "Cutoff",     80.0f, 20000.0f, 20000.0f, "Hz", 0));
        pReso_      = addParam(mpc::floatParam("reso",       "Reso",       0.0f,  90.0f,  0.0f, "%", 0));

        pAttack_    = addParam(mpc::logParam("attack",       "Attack",     0.5f, 500.0f,    1.0f, "ms", 1));
        pDecay_     = addParam(mpc::logParam("decay",        "Decay",     10.0f, 4000.0f, 4000.0f, "ms", 0));
        pSustain_   = addParam(mpc::floatParam("sustain",    "Sustain",    0.0f, 100.0f,  100.0f, "%", 0));
        pRelease_   = addParam(mpc::logParam("release",      "Release",    5.0f, 3000.0f,  20.0f, "ms", 0));

        pDrive_     = addParam(mpc::floatParam("drive",      "Drive",      0.0f, 100.0f,   0.0f, "%", 0));
        pLofi_      = addParam(mpc::floatParam("lofi",       "Lo-Fi",      0.0f, 100.0f,   0.0f, "%", 0));
        pTapeStop_  = addParam(mpc::boolParam("tape_stop",   "Tape Stop",  false));
        pStutter_   = addParam(mpc::choiceParam("stutter",   "Stutter",    { "Off", "1/8", "1/16", "1/32" }, 0));

        // --- Appended read-only 32-bar waveform overview meters (indices 36..67) ---
        for (int b = 0; b < 32; ++b)
        {
            char idBuf[16], nameBuf[16];
            std::snprintf(idBuf, sizeof(idBuf), "wave_%02d", b);
            std::snprintf(nameBuf, sizeof(nameBuf), "Wave %02d", b + 1);
            auto p = mpc::floatParam(idBuf, nameBuf, 0.0f, 1.0f, 0.55f, "", 2);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pWave_[b] = addParam(p);
        }

        // --- Appended BPM & Tap Tempo controls (indices 68..70) ---
        { auto p = mpc::floatParam("grab_bpm",  "Grab BPM",  50.0f, 200.0f, 120.0f, "BPM", 1); p.preserveOnProgramChange = true; pGrabBpm_ = addParam(p); }
        { auto p = mpc::choiceParam("bpm_mode", "BPM Mode",  { "Auto", "Proj", "Man" }, 0);    p.preserveOnProgramChange = true; pBpmMode_ = addParam(p); }
        { auto p = mpc::boolParam("tap_tempo",  "Tap Tempo", false);                           p.preserveOnProgramChange = true; pTapTempo_ = addParam(p); }

        // --- Appended EDIT Page per-slice controls (indices 71..79) ---
        { auto p = mpc::intParam("edit_slice",   "Slice #",     1, kMaxSlices, 1);                  p.preserveOnProgramChange = true; pEditSlice_ = addParam(p); }
        { auto p = mpc::floatParam("sl_start",   "Slice Start", 0.0f, 1.0f, 0.0f, "", 4);           p.preserveOnProgramChange = true; pSlStart_   = addParam(p); }
        { auto p = mpc::floatParam("sl_end",     "Slice End",   0.0f, 1.0f, 0.0625f, "", 4);        p.preserveOnProgramChange = true; pSlEnd_     = addParam(p); }
        { auto p = mpc::floatParam("sl_pitch",   "Slice Pitch",-24.0f, 24.0f, 0.0f, "st", 1);       p.preserveOnProgramChange = true; pSlPitch_   = addParam(p); }
        { auto p = mpc::floatParam("sl_level",   "Slice Level",-24.0f, 12.0f, 0.0f, "dB", 1);       p.preserveOnProgramChange = true; pSlLevel_   = addParam(p); }
        { auto p = mpc::boolParam("sl_rev",      "Slice Rev",   false);                             p.preserveOnProgramChange = true; pSlRev_     = addParam(p); }
        { auto p = mpc::boolParam("sl_loop",     "Slice Loop",  false);                             p.preserveOnProgramChange = true; pSlLoop_    = addParam(p); }
        { auto p = mpc::floatParam("grid_shift", "Grid Shift", -50.0f, 50.0f, 0.0f, "%", 1);        p.preserveOnProgramChange = true; pGridShift_ = addParam(p); }
        { auto p = mpc::boolParam("normalize",   "Normalize",   false);                             p.preserveOnProgramChange = true; pNormalize_ = addParam(p); }

        // --- Appended second half of 64-bar symmetrical waveform (indices 80..111) ---
        for (int b = 32; b < 64; ++b)
        {
            char idBuf[16], nameBuf[16];
            std::snprintf(idBuf, sizeof(idBuf), "wave_%02d", b);
            std::snprintf(nameBuf, sizeof(nameBuf), "Wave %02d", b + 1);
            auto p = mpc::floatParam(idBuf, nameBuf, 0.0f, 1.0f, 0.55f, "", 2);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pWave_[b] = addParam(p);
        }

        // --- Appended RAM Buffer toggle, export selector & Tape Explorer (indices 112..179) ---
        { auto p = mpc::boolParam("rec_buf",     "Rec Buffer", true);                           p.preserveOnProgramChange = true; pRecBuf_     = addParam(p); }
        { auto p = mpc::choiceParam("export_dest","Export To", { "External", "Internal" }, 0);  p.preserveOnProgramChange = true; pExportDest_ = addParam(p); }
        { auto p = mpc::boolParam("tape_play",   "Audition",   false);                          p.preserveOnProgramChange = true; pTapePlay_   = addParam(p); }
        { auto p = mpc::floatParam("tape_pos",   "Tape Pos",   0.0f, 1.0f, 1.0f, "", 4);        p.preserveOnProgramChange = true; pTapePos_    = addParam(p); }
        for (int b = 0; b < kTapeBars; ++b)
        {
            char idBuf[16], nameBuf[16];
            std::snprintf(idBuf, sizeof(idBuf), "tape_%02d", b);
            std::snprintf(nameBuf, sizeof(nameBuf), "Tape %02d", b + 1);
            auto p = mpc::floatParam(idBuf, nameBuf, 0.0f, 1.0f, 0.53f, "", 2);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pTapeWave_[b] = addParam(p);
        }

        // --- Appended Export Mode (Grab/Pad/Full) + High-Res 96-bar EDIT waveform extension (indices 180..212) ---
        { auto p = mpc::choiceParam("export_mode", "Export Mode", { "Grab", "Pad", "Full" }, 0); p.preserveOnProgramChange = true; pExportMode_ = addParam(p); }
        for (int b = 64; b < kWaveBars; ++b)
        {
            char idBuf[16], nameBuf[16];
            std::snprintf(idBuf, sizeof(idBuf), "wave_%02d", b);
            std::snprintf(nameBuf, sizeof(nameBuf), "Wave %02d", b + 1);
            auto p = mpc::floatParam(idBuf, nameBuf, 0.0f, 1.0f, 0.53f, "", 2);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pWave_[b] = addParam(p);
        }

        // --- Appended live passive chop boundary markers for EDIT OLED (indices 213..243) ---
        for (int m = 0; m < kChopMarkers; ++m)
        {
            char idBuf[16], nameBuf[16];
            std::snprintf(idBuf, sizeof(idBuf), "chop_%02d", m);
            std::snprintf(nameBuf, sizeof(nameBuf), "Chop %02d", m + 1);
            auto p = mpc::floatParam(idBuf, nameBuf, 0.0f, 1.0f, 0.0f, "", 4);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pChop_[m] = addParam(p);
        }

        // --- Appended live CAPTURE Grab Window markers (244, 246) & Prev Track AVRCP (245) ---
        { auto p = mpc::floatParam("tape_grab_start", "Tape Grab Start", 0.0f, 1.0f, 0.733f, "", 4); p.automatable = false; p.preserveOnProgramChange = true; pTapeGrabStart_ = addParam(p); }
        { auto p = mpc::boolParam("bt_prev",          "Prev Track",      false);                    p.preserveOnProgramChange = true; pBtPrev_        = addParam(p); }
        { auto p = mpc::floatParam("tape_grab_end",   "Tape Grab End",   0.0f, 1.0f, 1.0f,  "", 4); p.automatable = false; p.preserveOnProgramChange = true; pTapeGrabEnd_   = addParam(p); }

        // --- Appended v1.5 Action Pulse Halos, Header Toast & Jump Live (indices 247..257) ---
        auto addPulseParam = [&](const char* id, const char* name) {
            auto p = mpc::floatParam(id, name, 0.0f, 1.0f, 0.0f, "", 2);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            return addParam(p);
        };
        pPulse_[PulseGrab]   = addPulseParam("pulse_grab",   "Pulse Grab");
        pPulse_[PulseExport] = addPulseParam("pulse_export", "Pulse Export");
        pPulse_[PulseTap]    = addPulseParam("pulse_tap",    "Pulse Tap");
        pPulse_[PulseFlip]   = addPulseParam("pulse_flip",   "Pulse Flip");
        pPulse_[PulseNorm]   = addPulseParam("pulse_norm",   "Pulse Norm");
        pPulse_[PulsePrev]   = addPulseParam("pulse_prev",   "Pulse Prev");
        pPulse_[PulsePlay]   = addPulseParam("pulse_play",   "Pulse Play");
        pPulse_[PulseNext]   = addPulseParam("pulse_next",   "Pulse Next");
        pToastActive_        = addPulseParam("toast_active", "Toast Active");
        { auto p = mpc::boolParam("jump_live", "Jump Live", false); p.preserveOnProgramChange = true; pJumpLive_ = addParam(p); }
        pPulse_[PulseLive]   = addPulseParam("pulse_live",   "Pulse Live");

        // --- Appended RAM Buffer Purge button & pulse halo (indices 258..259) ---
        { auto p = mpc::boolParam("purge_buf", "Purge Buffer", false); p.preserveOnProgramChange = true; pPurgeBuf_ = addParam(p); }
        pPulse_[PulsePurge]  = addPulseParam("pulse_purge", "Pulse Purge");

        // --- Appended Header Telemetry / Toast readout & AVRCP Artist (indices 260..261) ---
        { auto p = mpc::intParam("header_info", "Header Info", 0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pHeaderInfo_ = addParam(p); }
        { auto p = mpc::intParam("bt_artist",   "BT Artist",   0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pBtArtist_   = addParam(p); }

        // --- Appended v2.0 Dedicated EXPORT Page controls (indices 262..269) ---
        { auto p = mpc::choiceParam("export_target",  "Export Target", { "New Kit", "Add Kit", "WAV" }, 0); p.preserveOnProgramChange = true; pExportTarget_  = addParam(p); }
        { auto p = mpc::choiceParam("pad_audio_mode", "Pad Audio",     { "Full Grab", "Trimmed" }, 0);      p.preserveOnProgramChange = true; pPadAudioMode_  = addParam(p); }
        { auto p = mpc::intParam("target_pad",        "Target Pad",    1, kMaxSlices, 1);                   p.preserveOnProgramChange = true; pTargetPad_     = addParam(p); }
        { auto p = mpc::choiceParam("export_choke",   "Export Choke",  { "Mute Grp", "Poly" }, 0);          p.preserveOnProgramChange = true; pExportChoke_   = addParam(p); }
        { auto p = mpc::boolParam("new_kit_btn",      "Start New Kit", false);                              p.preserveOnProgramChange = true; pNewKitBtn_     = addParam(p); }
        pPulse_[PulseNewKit] = addPulseParam("pulse_newkit", "Pulse New Kit");
        { auto p = mpc::intParam("export_preview",    "Export Preview",  0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pExportPreview_ = addParam(p); }
        { auto p = mpc::intParam("export_kit_info",   "Export Kit Info", 0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pExportKitInfo_ = addParam(p); }

        // --- Appended v2.1 Single-Workflow Telemetry, Zoom, Slice Audition & Interactive Pad Map (indices 270..307) ---
        { auto p = mpc::intParam("bt_state",       "BT State",       0, 3, 0);    p.automatable = false; p.preserveOnProgramChange = true; pBtState_       = addParam(p); }
        { auto p = mpc::floatParam("bt_meter_l",   "BT Meter L",     0.0f, 1.0f, 0.0f, "", 2); p.automatable = false; p.preserveOnProgramChange = true; pBtMeterL_ = addParam(p); }
        { auto p = mpc::floatParam("bt_meter_r",   "BT Meter R",     0.0f, 1.0f, 0.0f, "", 2); p.automatable = false; p.preserveOnProgramChange = true; pBtMeterR_ = addParam(p); }
        { auto p = mpc::intParam("bt_phone_vol",   "BT Phone Vol",   0, 1, 0);    p.automatable = false; p.preserveOnProgramChange = true; pBtPhoneVol_    = addParam(p); }
        { auto p = mpc::floatParam("hist_fill",    "Hist Fill",      0.0f, 1.0f, 0.0f, "", 2); p.automatable = false; p.preserveOnProgramChange = true; pHistFill_ = addParam(p); }
        { auto p = mpc::floatParam("hist_rec_dot", "Hist Rec Dot",   0.0f, 1.0f, 0.0f, "", 2); p.automatable = false; p.preserveOnProgramChange = true; pHistRecDot_ = addParam(p); }
        { auto p = mpc::choiceParam("tape_zoom",   "Tape Zoom",      { "Full", "1M", "15S" }, 0); p.preserveOnProgramChange = true; pTapeZoom_      = addParam(p); }
        { auto p = mpc::choiceParam("slice_zoom",  "Slice View",     { "All", "Zoom" }, 0);      p.preserveOnProgramChange = true; pSliceZoom_     = addParam(p); }
        { auto p = mpc::floatParam("zoom_sl_start","Zoom Start",     0.0f, 1.0f, 0.15f, "", 4);  p.preserveOnProgramChange = true; pZoomSlStart_   = addParam(p); }
        { auto p = mpc::floatParam("zoom_sl_end",  "Zoom End",       0.0f, 1.0f, 0.85f, "", 4);  p.preserveOnProgramChange = true; pZoomSlEnd_     = addParam(p); }
        { auto p = mpc::boolParam("play_slice",    "Play Slice",     false);                     p.preserveOnProgramChange = true; pPlaySlice_     = addParam(p); }
        pPulse_[PulsePlaySlice] = addPulseParam("pulse_playsl", "Pulse Play Slice");
        { auto p = mpc::choiceParam("export_bank", "Export Bank",    { "Bank A", "Bank B", "Bank C", "Bank D" }, 0); p.preserveOnProgramChange = true; pExportBank_ = addParam(p); }
        { auto p = mpc::choiceParam("export_bpad", "Export Bank Pad",{ "01","02","03","04","05","06","07","08","09","10","11","12","13","14","15","16" }, 0); p.preserveOnProgramChange = true; pExportBankPad_ = addParam(p); }
        for (int k = 0; k < 16; ++k)
        {
            char idBuf[20], nameBuf[20];
            std::snprintf(idBuf, sizeof(idBuf), "pad_cell_%02d", k);
            std::snprintf(nameBuf, sizeof(nameBuf), "Pad Cell %02d", k + 1);
            auto p = mpc::intParam(idBuf, nameBuf, 0, 3, (k == 0) ? 2 : 0);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pPadCell_[k] = addParam(p);
        }
        { auto p = mpc::boolParam("undo_pad",      "Undo Pad",       false);                     p.preserveOnProgramChange = true; pUndoPad_       = addParam(p); }
        pPulse_[PulseUndo] = addPulseParam("pulse_undo", "Pulse Undo");
        { auto p = mpc::choiceParam("export_folder","Export Folder", { "Kit Dir", "Flat" }, 0);  p.preserveOnProgramChange = true; pExportFolder_  = addParam(p); }
        { auto p = mpc::intParam("export_drive",   "Export Drive",   0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pExportDrive_   = addParam(p); }
        { auto p = mpc::intParam("slice_info",     "Slice Info",     0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pSliceInfo_     = addParam(p); }
        { auto p = mpc::intParam("tape_win_info",  "Tape Win Info",  0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pTapeWinInfo_   = addParam(p); }
        { auto p = mpc::intParam("kit_count_info", "Kit Count",      0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pKitCountInfo_  = addParam(p); }
        { auto p = mpc::floatParam("tape_aud_cursor","Tape Aud Cursor", 0.0f, 1.0f, 0.0f, "", 4); p.automatable = false; p.preserveOnProgramChange = true; pTapeAudCursor_ = addParam(p); }
        // --- Appended v2.1.3 3-Band Speaker EQ Mid control (index 308) ---
        { auto p = mpc::floatParam("mid", "Mid", -12.0f, 12.0f, 0.0f, "dB", 1); p.preserveOnProgramChange = true; pMid_ = addParam(p); }

        // --- Appended v3.0.0 Practice Studio (indices 309..335 - 100% additive, 0..308 untouched!) ---
        { auto p = mpc::floatParam("prac_speed",     "Speed",         50.0f, 130.0f, 100.0f, "%",  0); p.preserveOnProgramChange = true; pPracSpeed_     = addParam(p); }
        { auto p = mpc::intParam  ("prac_pitch",     "Pitch",         -12,   12,     0,      "st");    p.preserveOnProgramChange = true; pPracPitch_     = addParam(p); }
        { auto p = mpc::intParam  ("prac_fine",      "Fine Tune",     -50,   50,     0,      "ct");    p.preserveOnProgramChange = true; pPracFine_      = addParam(p); }
        { auto p = mpc::choiceParam("prac_focus",    "Stem Focus",    { "Full", "No Voc", "Vocals", "No Bass", "Bass+", "Bass+8v", "Drums", "No Drm" }, 0); p.preserveOnProgramChange = true; pPracFocus_ = addParam(p); }
        { auto p = mpc::floatParam("prac_focus_amt", "Focus Amt",     0.0f,  100.0f, 75.0f,  "%",  0); p.preserveOnProgramChange = true; pPracFocusAmt_  = addParam(p); }
        { auto p = mpc::choiceParam("prac_gap",      "Gap Drop",      { "Off", "3+1 Bar", "2+2 Bar", "1+1 Bar", "7+1 Bar", "Rand 25" }, 0); p.preserveOnProgramChange = true; pPracGap_ = addParam(p); }
        { auto p = mpc::choiceParam("prac_click",    "Click",         { "Off", "Count-In", "1/4", "1/8", "Gap Only" }, 0); p.preserveOnProgramChange = true; pPracClick_ = addParam(p); }
        { auto p = mpc::floatParam("prac_click_lvl", "Click Lvl",     -24.0f, 6.0f,  -6.0f,  "dB", 1); p.preserveOnProgramChange = true; pPracClickLvl_  = addParam(p); }
        { auto p = mpc::choiceParam("prac_step_mode","Step Mode",     { "Off", "+2%", "+5%", "+10%" }, 0); p.preserveOnProgramChange = true; pPracStepMode_ = addParam(p); }
        { auto p = mpc::choiceParam("prac_step_every","Every N",      { "1 Loop", "2 Loops", "4 Loops", "8 Loops" }, 1); p.preserveOnProgramChange = true; pPracStepEvery_ = addParam(p); }
        { auto p = mpc::floatParam("prac_step_tgt",  "Target %",      70.0f, 125.0f, 100.0f, "%",  0); p.preserveOnProgramChange = true; pPracStepTgt_   = addParam(p); }
        { auto p = mpc::boolParam ("prac_loop",      "Practice Loop", false);                           p.preserveOnProgramChange = true; pPracLoop_      = addParam(p); }
        { auto p = mpc::choiceParam("prac_countin",  "Count-In",      { "Off", "1 Bar", "2 Bars" }, 0); p.preserveOnProgramChange = true; pPracCountIn_   = addParam(p); }
        { auto p = mpc::choiceParam("prac_drone",    "Drone",         { "Off", "Key Root", "A440" }, 0); p.preserveOnProgramChange = true; pPracDrone_    = addParam(p); }
        { auto p = mpc::choiceParam("prac_pads",     "Pad Mode",      { "Chops", "Remote", "Drums" }, 0); p.preserveOnProgramChange = true; pPracPads_    = addParam(p); }
        { auto p = mpc::choiceParam("prac_bm_slot",  "Bookmark",      { "A", "B", "C", "D" }, 0);       p.preserveOnProgramChange = true; pPracBmSlot_    = addParam(p); }
        { auto p = mpc::boolParam ("prac_bm_set",    "Set BM",        false);                           p.preserveOnProgramChange = true; pPracBmSet_     = addParam(p); }
        for (int b = 0; b < 4; ++b)
        {
            char idBuf[24], nmBuf[24];
            std::snprintf(idBuf, sizeof(idBuf), "prac_bm_st_%d", b);
            std::snprintf(nmBuf, sizeof(nmBuf), "BM State %c", 'A' + b);
            auto p = mpc::intParam(idBuf, nmBuf, 0, 2, 0);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pPracBmState_[b] = addParam(p);
        }
        { auto p = mpc::floatParam("prac_pocket_pos","Pocket Pos",    0.0f, 1.0f, 0.5f, "", 3); p.automatable = false; p.preserveOnProgramChange = true; pPracPocketPos_ = addParam(p); }
        { auto p = mpc::intParam  ("prac_pocket_txt","Pocket Info",   0, 1, 0);                 p.automatable = false; p.preserveOnProgramChange = true; pPracPocketTxt_ = addParam(p); }
        { auto p = mpc::intParam  ("prac_header",    "Practice Hdr",  0, 1, 0);                 p.automatable = false; p.preserveOnProgramChange = true; pPracHeader_    = addParam(p); }
        // Retain the old display ID and index so existing projects still load.
        { auto p = mpc::intParam  ("prac_key_chord", "Loop Length",   0, 1, 0);                 p.automatable = false; p.preserveOnProgramChange = true; pPracLength_    = addParam(p); }
        { auto p = mpc::intParam  ("prac_step_info", "Step Info",     0, 1, 0);                 p.automatable = false; p.preserveOnProgramChange = true; pPracStepInfo_  = addParam(p); }
        { auto p = mpc::boolParam ("print_practice",  "Print Prac FX",   false);                  p.preserveOnProgramChange = true; pPrintPractice_ = addParam(p); }
        // --- Appended v3.0.1 Export Location Presets & Confirmation Modal (indices 336..339) ---
        { auto p = mpc::choiceParam("export_path",    "Export Path",     { "BT Exports", "Samples", "Drum Kits", "Drive Root" }, 0); p.preserveOnProgramChange = true; pExportPath_ = addParam(p); }
        { auto p = mpc::boolParam ("export_cfm_show", "Export Cfm Show", false);                  p.automatable = false; p.preserveOnProgramChange = true; pExportCfmShow_ = addParam(p); }
        { auto p = mpc::intParam  ("export_cfm_what", "Export Cfm What", 0, 1, 0);                p.automatable = false; p.preserveOnProgramChange = true; pExportCfmWhat_ = addParam(p); }
        { auto p = mpc::intParam  ("export_cfm_path", "Export Cfm Path", 0, 1, 0);                p.automatable = false; p.preserveOnProgramChange = true; pExportCfmPath_ = addParam(p); }
        // --- Appended v3.1.0 Beat-Snapped Draggable Practice Loop Wings (indices 340..341) ---
        { auto p = mpc::floatParam("prac_loop_start", "Prac Loop Start", 0.0f, 1.0f, 0.733f, "", 4); p.automatable = false; p.preserveOnProgramChange = true; pPracLoopStart_ = addParam(p); }
        { auto p = mpc::floatParam("prac_loop_end",   "Prac Loop End",   0.0f, 1.0f, 1.0f,   "", 4); p.automatable = false; p.preserveOnProgramChange = true; pPracLoopEnd_   = addParam(p); }
        // --- Appended v3.1.1 Double-Tap Knob Reset Triggers (indices 342..357, 16 knobs) ---
        static const char* kRstIds[kNumKnobResets] = {
            "rst_master", "rst_bass", "rst_mid", "rst_treble",
            "rst_tape_pos", "rst_grab_bpm", "rst_sense", "rst_grid_shift",
            "rst_sl_pitch", "rst_sl_level", "rst_stem_focus", "rst_prac_speed",
            "rst_prac_pitch", "rst_prac_fine", "rst_focus_amt", "rst_click_lvl"
        };
        static const char* kRstNames[kNumKnobResets] = {
            "Rst Master", "Rst Bass", "Rst Mid", "Rst Treble",
            "Rst Tape Pos", "Rst Grab BPM", "Rst Sense", "Rst Grid Shift",
            "Rst Slice Pitch", "Rst Slice Level", "Rst Stem Focus", "Rst Speed",
            "Rst Pitch", "Rst Fine Tune", "Rst Focus Amt", "Rst Click Lvl"
        };
        for (int k = 0; k < kNumKnobResets; ++k)
        {
            auto p = mpc::boolParam(kRstIds[k], kRstNames[k], false);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pKnobReset_[k] = addParam(p);
            prevKnobReset_[k].store(false, std::memory_order_relaxed);
        }
        // --- Appended v3.1.2 Practice OLED Transport & Bar-Nudge Triggers (indices 358..361) ---
        { auto p = mpc::boolParam("prac_nudge_back", "Prac -1 Bar",  false); p.automatable = false; p.preserveOnProgramChange = true; pPracNudgeBack_ = addParam(p); }
        { auto p = mpc::boolParam("prac_nudge_fwd",  "Prac +1 Bar",  false); p.automatable = false; p.preserveOnProgramChange = true; pPracNudgeFwd_  = addParam(p); }
        { auto p = mpc::boolParam("prac_restart_btn","Prac Restart", false); p.automatable = false; p.preserveOnProgramChange = true; pPracRestartBtn_= addParam(p); }
        { auto p = mpc::boolParam("prac_step_run",   "Step Restart", false); p.automatable = false; p.preserveOnProgramChange = true; pPracStepRun_   = addParam(p); }
        // --- Appended v3.1.3 Practice Window Pan (drag between wings to slide entire loop!) (index 362) ---
        { auto p = mpc::floatParam("prac_loop_pan",  "Prac Loop Pan", 0.0f, 1.0f, 0.866f, "", 4); p.automatable = false; p.preserveOnProgramChange = true; pPracLoopPan_ = addParam(p); }
        // --- Appended v3.1.4 Zoomed Waveform View Pan Buttons (◀ / ▶ across Full buffer!) (indices 363..364) ---
        { auto p = mpc::boolParam("tape_view_back", "View Pan Back", false); p.automatable = false; p.preserveOnProgramChange = true; pTapeViewBack_ = addParam(p); }
        { auto p = mpc::boolParam("tape_view_fwd",  "View Pan Fwd",  false); p.automatable = false; p.preserveOnProgramChange = true; pTapeViewFwd_  = addParam(p); }
        // --- Appended v3.3.0 Dedicated SAMPLE Stem Isolation, Direct PRACTICE Export Loop & SAMPLE Double-Tap Resets (indices 365..379) ---
        { auto p = mpc::choiceParam("sample_stem",     "Sample Stem",  { "Full", "No Voc", "Vocals", "No Bass", "Bass+", "Bass+8v", "Drums", "No Drm" }, 0); p.preserveOnProgramChange = true; pSampleStem_ = addParam(p); }
        { auto p = mpc::floatParam ("sample_stem_amt", "Stem Amt",     0.0f, 100.0f, 100.0f, "%", 0); p.preserveOnProgramChange = true; pSampleStemAmt_ = addParam(p); }
        { auto p = mpc::boolParam  ("prac_export_loop","Export Loop",  false); p.preserveOnProgramChange = true; pPracExportLoop_ = addParam(p); }
        static const char* kSmplRstIds[kNumSampleResets] = {
            "rst_smpl_pitch", "rst_smpl_fine", "rst_smpl_stem_amt",
            "rst_cutoff", "rst_reso", "rst_drive", "rst_lofi",
            "rst_attack", "rst_decay", "rst_sustain", "rst_release"
        };
        static const char* kSmplRstNames[kNumSampleResets] = {
            "Rst Sample Pitch", "Rst Sample Fine", "Rst Stem Amt",
            "Rst Cutoff", "Rst Reso", "Rst Drive", "Rst Lo-Fi",
            "Rst Attack", "Rst Decay", "Rst Sustain", "Rst Release"
        };
        for (int k = 0; k < kNumSampleResets; ++k)
        {
            auto p = mpc::boolParam(kSmplRstIds[k], kSmplRstNames[k], false);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pSampleReset_[k] = addParam(p);
            prevSampleReset_[k].store(false, std::memory_order_relaxed);
        }
        { auto p = mpc::intParam("sample_info", "Sample Info", 0, 1, 0); p.automatable = false; p.preserveOnProgramChange = true; pSampleInfo_ = addParam(p); }
        // --- Appended v3.3.1 SAMPLE Page Section On/Off Bypass Toggles (indices 380..382, default ON) ---
        { auto p = mpc::boolParam("sample_row0_on", "Sample Tone On", true); p.preserveOnProgramChange = true; pSampleRow0On_ = addParam(p); }
        { auto p = mpc::boolParam("sample_row1_on", "Sample FX On",   true); p.preserveOnProgramChange = true; pSampleRow1On_ = addParam(p); }
        { auto p = mpc::boolParam("sample_row2_on", "Sample Env On",  true); p.preserveOnProgramChange = true; pSampleRow2On_ = addParam(p); }
        // --- Appended v3.3.2 SAMPLE Page Whole-Sample Play Toggle & Playhead Cursor (indices 383..384) ---
        { auto p = mpc::boolParam ("sample_play",   "Play Sample",   false); p.preserveOnProgramChange = true; pSamplePlay_ = addParam(p); }
        { auto p = mpc::floatParam("sample_cursor", "Sample Cursor", 0.0f, 1.0f, 0.0f, "", 4); p.automatable = false; p.preserveOnProgramChange = true; pSampleCursor_ = addParam(p); }
        // --- Appended v3.4.0 LCD Stepper Left/Right Arrow Buttons (indices 385..392, touch-only) ---
        static const struct { const char* id; const char* name; } kStepBtns[kNumChoiceSteps] = {
            { "step_smpl_stem_prev", "Sample Stem Prev" },
            { "step_smpl_stem_next", "Sample Stem Next" },
            { "step_prac_stem_prev", "Prac Stem Prev"   },
            { "step_prac_stem_next", "Prac Stem Next"   },
            { "step_prac_pad_prev",  "Prac Pad Prev"    },
            { "step_prac_pad_next",  "Prac Pad Next"    },
            { "step_exp_path_prev",  "Export Path Prev" },
            { "step_exp_path_next",  "Export Path Next" },
        };
        for (int k = 0; k < kNumChoiceSteps; ++k)
        {
            auto p = mpc::boolParam(kStepBtns[k].id, kStepBtns[k].name, false);
            p.automatable = false;
            p.preserveOnProgramChange = true;
            pChoiceStep_[k] = addParam(p);
            prevChoiceStep_[k].store(false, std::memory_order_relaxed);
        }
        for (int s = 0; s < kNumChoiceStepTargets; ++s)
            choiceStepDelta_[s].store(0, std::memory_order_relaxed);

        // Flip is a button edge, not a value for a preset to change.
        params_[(size_t)pFlipPads_].preserveOnProgramChange = true;

        initPrograms();
        initDefaultSliceTables();
    }

    ~BTSampler() override
    {
        stopWorkers();
    }

    void prepare(double sr, int /*maxBlockSize*/) override
    {
        sr_ = sr > 8000.0 ? sr : 44100.0;
        btSink_.setHostSampleRate(sr_);

        // Allocate 10-min (or 4-min on 32-bit ARM) stereo 16-bit rolling history once.
        if (historyBuf_.empty())
        {
            size_t wantFrames = (size_t)kHistorySeconds * (size_t)std::llround(sr_);
            try {
                historyBuf_.assign(wantFrames * 2, 0);
                historyCapFrames_ = wantFrames;
            } catch (...) {
                // Graceful fallback to 2 minutes if RAM is tight
                size_t fallbackFrames = 120u * (size_t)std::llround(sr_);
                historyBuf_.assign(fallbackFrames * 2, 0);
                historyCapFrames_ = fallbackFrames;
            }
        }

        // Pre-allocate active sample bank slots (up to 32s each) and seed demo loop once
        if (banks_[0].interleaved.empty())
        {
            const size_t maxCap = (size_t)kMaxGrabSeconds * (size_t)std::llround(sr_) * 2;
            banks_[0].interleaved.reserve(maxCap);
            banks_[1].interleaved.reserve(maxCap);
            synthesizeDemoLoop(banks_[0], sr_);
            cleanBank_ = banks_[0];
            activeBank_.store(0, std::memory_order_release);
            lastAudioBank_ = 0;
            recomputeSlicesIntoInactive(0, getInt(pSliceMode_), getInt(pSlices_), get(pSense_), getBool(pFlipPads_));
            updateWaveformMeters(banks_[0], false);
            updateChopMarkerParams(false);
            loadSliceIntoEditParams(0, false);
            updateTapeGrabStartParam(false);
            updatePadCellParams(false);
        }

        // Smoothers & EQ
        masterSm_.setTime(15.0f, sr_);
        btLevelSm_.setTime(15.0f, sr_);
        btPhoneVolSm_.setTime(20.0f, sr_);
        padLevelSm_.setTime(15.0f, sr_);
        duckSm_.setTime(25.0f, sr_);
        btGateSm_.setTime(12.0f, sr_);
        auditionSm_.setTime(18.0f, sr_);
        pracLoopSm_.setTime(15.0f, sr_);
        samplePlaySm_.setTime(15.0f, sr_);

        masterSm_.snap(dbToLin(get(pMaster_)));
        btLevelSm_.snap(dbToLin(get(pBtLevel_)));
        btPhoneVolSm_.snap(btSink_.phoneVolumeGain());
        padLevelSm_.snap(dbToLin(get(pPadLevel_)));
        duckSm_.snap(1.0f);
        btGateSm_.snap(0.0f);
        auditionSm_.snap(0.0f);
        pracLoopSm_.snap(0.0f);
        samplePlaySm_.snap(0.0f);

        bassEq_.reset();
        midEq_.reset();
        trebleEq_.reset();
        updateSpeakerEq(get(pBass_), get(pMid_), get(pTreble_), true);

        // Practice Studio DSP preparation (all buffers pre-allocated here - 0 allocations in process()!)
        timeStretch_.prepare(sr_);
        stemFocus_.prepare(sr_);
        gapDrop_.prepare(sr_);
        pracClickDrone_.prepare(sr_);
        pracDrums_.prepare(sr_);
        padPocket_.reset();
        pracMidiRemote_.reset();
        stepUp_.startSession(get(pPracSpeed_));

        for (auto& v : voices_) v.prepare(sr_);
        sampleAudVoice_.prepare(sr_);

#ifndef BTS_OFFLINE_TEST
        startWorkers();
#endif
    }

    void reset() override
    {
        for (auto& v : voices_) v.reset();
        sampleAudVoice_.reset();
        prevSamplePlayAudio_ = false;
        samplePlayRestart_.store(false, std::memory_order_release);
        stopSamplePlayNotifyReq_.store(false, std::memory_order_release);
        bassEq_.reset();
        midEq_.reset();
        trebleEq_.reset();
        timeStretch_.reset();
        stemFocus_.reset();
        gapDrop_.reset();
        pracClickDrone_.reset();
        pracDrums_.reset();
        padPocket_.reset();
        pracMidiRemote_.reset();
        pracCountInSamples_ = 0;
        pracCountInBeatsLeft_ = 0;
        pitchBendSemis_ = 0.0f;
        syncActionButtons();
    }

    void syncActionButtons()
    {
        prevPairMode_.store(getBool(pPairMode_), std::memory_order_relaxed);
        prevBtPlay_.store(getBool(pBtPlay_), std::memory_order_relaxed);
        prevBtNext_.store(getBool(pBtNext_), std::memory_order_relaxed);
        prevBtPrev_.store(getBool(pBtPrev_), std::memory_order_relaxed);
        prevGrabNow_.store(getBool(pGrabNow_), std::memory_order_relaxed);
        prevExportKit_.store(getBool(pExportKit_), std::memory_order_relaxed);
        prevJumpLive_.store(getBool(pJumpLive_), std::memory_order_relaxed);
        prevPurgeBuf_.store(getBool(pPurgeBuf_), std::memory_order_relaxed);
        prevNewKit_.store(getBool(pNewKitBtn_), std::memory_order_relaxed);
        prevUndoPad_.store(getBool(pUndoPad_), std::memory_order_relaxed);
        prevPlaySlice_.store(getBool(pPlaySlice_), std::memory_order_relaxed);
        prevFlip_.store(getBool(pFlipPads_), std::memory_order_relaxed);
        prevTapTempo_.store(getBool(pTapTempo_), std::memory_order_relaxed);
        prevNormalize_.store(getBool(pNormalize_), std::memory_order_relaxed);
        knobResetMask_.store(0, std::memory_order_release);
        for (int k = 0; k < kNumKnobResets; ++k)
            prevKnobReset_[k].store(getBool(pKnobReset_[k]), std::memory_order_relaxed);
        sampleResetMask_.store(0, std::memory_order_release);
        for (int k = 0; k < kNumSampleResets; ++k)
            prevSampleReset_[k].store(getBool(pSampleReset_[k]), std::memory_order_relaxed);
        for (int s = 0; s < kNumChoiceStepTargets; ++s)
            choiceStepDelta_[s].store(0, std::memory_order_release);
        for (int k = 0; k < kNumChoiceSteps; ++k)
            prevChoiceStep_[k].store(getBool(pChoiceStep_[k]), std::memory_order_relaxed);
        prevPracExportLoop_.store(getBool(pPracExportLoop_), std::memory_order_relaxed);
        pracExportLoopReq_.store(false, std::memory_order_release);
        prevPracNudgeBack_.store(getBool(pPracNudgeBack_), std::memory_order_relaxed);
        prevPracNudgeFwd_.store(getBool(pPracNudgeFwd_), std::memory_order_relaxed);
        prevPracRestartBtn_.store(getBool(pPracRestartBtn_), std::memory_order_relaxed);
        prevPracStepRun_.store(getBool(pPracStepRun_), std::memory_order_relaxed);
        prevTapeViewBack_.store(getBool(pTapeViewBack_), std::memory_order_relaxed);
        prevTapeViewFwd_.store(getBool(pTapeViewFwd_), std::memory_order_relaxed);
        pracNudgeReq_.store(0, std::memory_order_release);
        tapeViewPanReq_.store(0, std::memory_order_release);
        pracStepRunReq_.store(false, std::memory_order_release);
        // Note: project-loaded stagedBank_ is swapped lock-free on sampleWorkerLoop() via inactive slot
    }

    void parameterChanged(int index, float plain) override
    {
        if (index == pTapePlay_ || index == pSamplePlay_ || index == pPracLoop_)
        {
            // These switches are mutually exclusive. A stored switch position
            // alone must never start audio when an MPC project opens.
            if (plain >= 0.5f) playingControl_.store(index, std::memory_order_release);
            else
            {
                int active = index;
                playingControl_.compare_exchange_strong(active, -1, std::memory_order_acq_rel);
            }
        }
        if (index == pPracBmSet_) bookmarkArmed_.store(plain >= 0.5f, std::memory_order_release);

        // Track last user touch so background UI refreshes never collide with touchscreen taps/drags
        if (!syncingSliceParams_.load(std::memory_order_relaxed)
            && !syncingTapePos_.load(std::memory_order_relaxed)
            && !syncingTapeWindow_.load(std::memory_order_relaxed)
            && !syncingPracWings_.load(std::memory_order_relaxed)
            && !syncingExportPad_.load(std::memory_order_relaxed)
            && !syncingPracParams_.load(std::memory_order_relaxed)
            && index != pBtStatus_ && index != pHistInfo_ && index != pTapeGrabStart_ && index != pTapeGrabEnd_
            && index != pToastActive_ && index != pHeaderInfo_ && index != pBtArtist_
            && index != pExportPreview_ && index != pExportKitInfo_ && index != 267
            && !(index >= 247 && index <= 255) && index != 257 && index != 259
            && !(index >= 36 && index <= 67) && !(index >= 80 && index <= 111)
            && !(index >= 116 && index <= 179) && !(index >= 181 && index <= 243)
            && !(index >= 270 && index <= 275) && index != 281
            && !(index >= 284 && index <= 299) && index != 301
            && !(index >= 303 && index <= 307)
            && !(index >= 326 && index <= 334)
            && !(index >= 337 && index <= 339)
            && !(index >= 342 && index <= 364)
            && !(index >= 367 && index <= 379)
            && index != pSampleCursor_)
        {
            lastUserTouchMs_.store(nowMs(), std::memory_order_relaxed);
        }

        // Keep parameterChanged trivial & lock-free (may be called from any thread).
        if (index == pBtActive_)
        {
            // Project restore uses setEnabled() directly, never this live edge.
            btSink_.setEnabledFromButton(plain >= 0.5f);
        }
        else if (index == pPairMode_)
        {
            // Echoing a saved ON position does not open a new pairing session.
            const bool on = plain >= 0.5f;
            const bool wasOn = prevPairMode_.exchange(on, std::memory_order_relaxed);
            if (!on || !wasOn) btSink_.setPairMode(on);
        }
        else if (index == pBtPlay_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevBtPlay_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                clearPadMuteHold_.store(true, std::memory_order_release);
                btSink_.triggerPlayPause();
                triggerPulse(PulsePlay, 400);
                transportToast_.store(PulsePlay, std::memory_order_release);
            }
        }
        else if (index == pBtNext_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevBtNext_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                clearPadMuteHold_.store(true, std::memory_order_release);
                btSink_.triggerNextTrack();
                triggerPulse(PulseNext, 400);
                transportToast_.store(PulseNext, std::memory_order_release);
            }
        }
        else if (index == pBtPrev_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevBtPrev_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                clearPadMuteHold_.store(true, std::memory_order_release);
                btSink_.triggerPrevTrack();
                triggerPulse(PulsePrev, 400);
                transportToast_.store(PulsePrev, std::memory_order_release);
            }
        }
        else if (index == pGrabNow_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevGrabNow_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseGrab, 550);
                grabReq_.post();
            }
        }
        else if (index == pExportKit_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevExportKit_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseExport, 700);
                exportOnSinceMs_.store(nowMs(), std::memory_order_release);
                exportArmed_.store(true, std::memory_order_release);
            }
        }
        else if (index == pJumpLive_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevJumpLive_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseLive, 450);
                jumpLiveReq_.post();
            }
        }
        else if (index == pPurgeBuf_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevPurgeBuf_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulsePurge, 600);
                purgeReq_.post();
            }
        }
        else if (index == pNewKitBtn_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevNewKit_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseNewKit, 550);
                newKitReq_.post();
            }
        }
        else if (index == pExportMode_ || index == pExportTarget_ || index == pPadAudioMode_
                 || index == pExportChoke_ || index == pExportFolder_ || index == pExportDest_
                 || index == pExportPath_ || index == pExportCfmShow_)
        {
            exportInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pTargetPad_)
        {
            if (!syncingExportPad_.load(std::memory_order_acquire))
            {
                targetPadSyncReq_.store(mpc::clamp((int)std::lround(plain) - 1, 0, kMaxSlices - 1),
                                        std::memory_order_release);
            }
            exportInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pExportBank_)
        {
            if (!syncingExportPad_.load(std::memory_order_acquire))
            {
                exportBankReq_.store(mpc::clamp((int)std::lround(plain), 0, 3), std::memory_order_release);
            }
        }
        else if (index == pExportBankPad_)
        {
            if (!syncingExportPad_.load(std::memory_order_acquire))
            {
                exportBankPadReq_.store(mpc::clamp((int)std::lround(plain), 0, 15), std::memory_order_release);
            }
        }
        else if (index == pUndoPad_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevUndoPad_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseUndo, 500);
                undoPadReq_.post();
            }
        }
        else if (index == pPlaySlice_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevPlaySlice_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev && (nowMs() - ctorMs_) > 400)
            {
                triggerPulse(PulsePlaySlice, 280);
                playSliceReq_.store(true, std::memory_order_release);
            }
        }
        else if (index == pTapeZoom_)
        {
            tapeZoomReq_.post();
        }
        else if (index == pSliceZoom_)
        {
            sliceZoomDirty_.store(true, std::memory_order_release);
        }
        else if (index == pZoomSlStart_ || index == pZoomSlEnd_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                const int bIdx = activeBank_.load(std::memory_order_acquire);
                const uint32_t total = banks_[bIdx].numFrames;
                if (total > 64)
                {
                    const uint32_t zS = sliceZoomStartFrame_.load(std::memory_order_acquire);
                    const uint32_t zE = sliceZoomEndFrame_.load(std::memory_order_acquire);
                    if (zE > zS + 32)
                    {
                        float zp = mpc::clamp(plain, 0.0f, 1.0f);
                        uint32_t frame = zS + (uint32_t)std::llround((double)zp * (double)(zE - zS));
                        float fullNorm = mpc::clamp((float)frame / (float)(total - 2), 0.0f, 1.0f);
                        float gNorm = currentGridShiftNorm();
                        int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                        if (index == pZoomSlStart_)
                        {
                            float v = mpc::clamp(fullNorm - gNorm, 0.0f, 0.995f);
                            sliceEdits_[(size_t)idx].startNorm.store(v, std::memory_order_relaxed);
                            if (idx > 0)
                            {
                                float prevEnd = std::max(0.005f, v);
                                sliceEdits_[(size_t)(idx - 1)].endNorm.store(prevEnd, std::memory_order_relaxed);
                            }
                            float curE = sliceEdits_[(size_t)idx].endNorm.load(std::memory_order_relaxed);
                            if (curE >= 0.0f && curE <= v + 0.004f)
                                sliceEdits_[(size_t)idx].endNorm.store(std::min(1.0f, v + 0.005f), std::memory_order_relaxed);
                        }
                        else
                        {
                            float v = mpc::clamp(fullNorm - gNorm, 0.005f, 1.0f);
                            sliceEdits_[(size_t)idx].endNorm.store(v, std::memory_order_relaxed);
                            const int sliceCount = slices_[activeSlice_.load(std::memory_order_acquire)].count;
                            if (idx + 1 < sliceCount && idx + 1 < kMaxSlices)
                            {
                                float nextStart = std::min(0.995f, v);
                                sliceEdits_[(size_t)(idx + 1)].startNorm.store(nextStart, std::memory_order_relaxed);
                            }
                            float curS = sliceEdits_[(size_t)idx].startNorm.load(std::memory_order_relaxed);
                            if (curS >= 0.0f && v <= curS + 0.004f)
                                sliceEdits_[(size_t)idx].startNorm.store(std::max(0.0f, v - 0.005f), std::memory_order_relaxed);
                        }
                        zoomEditSyncDirty_.store(true, std::memory_order_release);
                        chopMarkersDirty_.store(true, std::memory_order_release);
                        sliceInfoDirty_.store(true, std::memory_order_release);
                    }
                }
            }
        }
        else if (index == pSliceMode_ || index == pSlices_ ||
                 (index == pSense_ && getInt(pSliceMode_) == 1))
        {
            // Only Auto uses sensitivity. In Grid or Keys keep the current
            // slice edits, including any edits the host is saving right now.
            flipActive_.store(false, std::memory_order_relaxed);
            resetAllSliceEdits();
            resliceReq_.post();
            if (index == pSlices_) headerInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pStartTrim_ || index == pEndTrim_)
        {
            chopMarkersDirty_.store(true, std::memory_order_release);
        }
        else if (index == pFlipPads_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevFlip_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseFlip, 520);
                flipActive_.store(true, std::memory_order_relaxed);
                flipReq_.post();
            }
        }
        else if (index == pPracSpeed_)
        {
            if (!syncingPracParams_.load(std::memory_order_acquire))
            {
                pracManualSpeedReq_.store(mpc::clamp(plain, 50.0f, 130.0f), std::memory_order_release);
            }
            pracInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pPracPitch_ || index == pPracFine_ || index == pPracFocus_ || index == pPracFocusAmt_
                 || index == pPracGap_ || index == pPracClick_ || index == pPracStepMode_
                 || index == pPracStepEvery_ || index == pPracStepTgt_ || index == pPracCountIn_
                 || index == pPracDrone_ || index == pPracPads_ || index == pPrintPractice_)
        {
            // Practice tab is 100% decoupled from Sampling/SLICE/EXPORT - never mutates active sample bank!
            pracInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pSampleStem_ || index == pSampleStemAmt_ || index == pSampleRow0On_)
        {
            stemBankDirty_.store(true, std::memory_order_release);
            headerInfoDirty_.store(true, std::memory_order_release);
            exportInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pPracLoop_)
        {
            if (!syncingPracParams_.load(std::memory_order_acquire))
            {
                if (plain >= 0.5f)
                {
                    // Mutually exclusive with CAPTURE LIVE AUDITION & SAMPLE PLAY so they never fight each other
                    if (getBool(pTapePlay_))
                    {
                        set(pTapePlay_, 0.0f);
                        stopTapePlayNotifyReq_.store(true, std::memory_order_release);
                    }
                    if (getBool(pSamplePlay_))
                    {
                        set(pSamplePlay_, 0.0f);
                        stopSamplePlayNotifyReq_.store(true, std::memory_order_release);
                    }
                    pracRestartReq_.store(true, std::memory_order_release);
                    // Only run auto Beat-1 grab alignment if user hasn't set custom wings or a Bookmark!
                    if (!pracWingCustom_.load(std::memory_order_acquire)
                        && pracBmLoopEnd_.load(std::memory_order_acquire) == 0
                        && pracAlignedEnd_.load(std::memory_order_acquire) == 0)
                    {
                        pracAlignReq_.store(true, std::memory_order_release);
                    }
                }
            }
            pracInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pPracBmSlot_)
        {
            if (!syncingPracParams_.load(std::memory_order_acquire))
            {
                pracBmTapReq_.store(mpc::clamp((int)std::lround(plain), 0, 3), std::memory_order_release);
            }
        }
        else if (index == pTapTempo_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevTapTempo_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseTap, 200);
                handleTapTempo(nowMs());
            }
        }
        else if (index == pEditSlice_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                int idx = mpc::clamp((int)std::lround(plain) - 1, 0, kMaxSlices - 1);
                editSliceReq_.store(idx, std::memory_order_release);
            }
        }
        else if (index == pSlStart_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                // Ignore immediate MPC host echo right after loadSliceIntoEditParams()
                if ((nowMs() - lastSyncSliceMs_.load(std::memory_order_relaxed)) < 160
                    && std::fabs(plain - lastSyncedSlStart_.load(std::memory_order_relaxed)) < 0.002f)
                    return;
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                float gNorm = currentGridShiftNorm();
                float v = mpc::clamp(plain - gNorm, 0.0f, 0.995f);
                sliceEdits_[(size_t)idx].startNorm.store(v, std::memory_order_relaxed);
                // Link contiguous chop boundary: previous slice ends right where this slice starts
                if (idx > 0)
                {
                    float prevEnd = std::max(0.005f, v);
                    sliceEdits_[(size_t)(idx - 1)].endNorm.store(prevEnd, std::memory_order_relaxed);
                    float prevStart = sliceEdits_[(size_t)(idx - 1)].startNorm.load(std::memory_order_relaxed);
                    if (prevStart >= 0.0f && prevStart >= prevEnd - 0.004f)
                        sliceEdits_[(size_t)(idx - 1)].startNorm.store(std::max(0.0f, prevEnd - 0.005f), std::memory_order_relaxed);
                }
                // Ensure this slice's end stays strictly after start (and push next slice start if needed)
                float curEnd = mpc::clamp(get(pSlEnd_) - gNorm, 0.005f, 1.0f);
                if (curEnd <= v + 0.004f)
                {
                    float newEnd = std::min(1.0f, v + 0.005f);
                    sliceEdits_[(size_t)idx].endNorm.store(newEnd, std::memory_order_relaxed);
                    if (idx + 1 < kMaxSlices)
                        sliceEdits_[(size_t)(idx + 1)].startNorm.store(std::min(0.995f, newEnd), std::memory_order_relaxed);
                }
                chopMarkersDirty_.store(true, std::memory_order_release);
                sliceInfoDirty_.store(true, std::memory_order_release);
            }
        }
        else if (index == pSlEnd_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                if ((nowMs() - lastSyncSliceMs_.load(std::memory_order_relaxed)) < 160
                    && std::fabs(plain - lastSyncedSlEnd_.load(std::memory_order_relaxed)) < 0.002f)
                    return;
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                float gNorm = currentGridShiftNorm();
                float v = mpc::clamp(plain - gNorm, 0.005f, 1.0f);
                sliceEdits_[(size_t)idx].endNorm.store(v, std::memory_order_relaxed);
                // Link contiguous chop boundary: following slice starts right where this slice ends
                const int sliceCount = slices_[activeSlice_.load(std::memory_order_acquire)].count;
                if (idx + 1 < sliceCount && idx + 1 < kMaxSlices)
                {
                    float nextStart = std::min(0.995f, v);
                    sliceEdits_[(size_t)(idx + 1)].startNorm.store(nextStart, std::memory_order_relaxed);
                    float nextEnd = sliceEdits_[(size_t)(idx + 1)].endNorm.load(std::memory_order_relaxed);
                    if (nextEnd >= 0.0f && nextEnd <= nextStart + 0.004f)
                        sliceEdits_[(size_t)(idx + 1)].endNorm.store(std::min(1.0f, nextStart + 0.005f), std::memory_order_relaxed);
                }
                float curStart = mpc::clamp(get(pSlStart_) - gNorm, 0.0f, 0.995f);
                if (v <= curStart + 0.004f)
                {
                    float newStart = std::max(0.0f, v - 0.005f);
                    sliceEdits_[(size_t)idx].startNorm.store(newStart, std::memory_order_relaxed);
                    if (idx > 0)
                        sliceEdits_[(size_t)(idx - 1)].endNorm.store(std::max(0.005f, newStart), std::memory_order_relaxed);
                }
                chopMarkersDirty_.store(true, std::memory_order_release);
                sliceInfoDirty_.store(true, std::memory_order_release);
            }
        }
        else if (index == pSlPitch_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                sliceEdits_[(size_t)idx].pitchSemis.store(plain, std::memory_order_relaxed);
                sliceInfoDirty_.store(true, std::memory_order_release);
            }
        }
        else if (index == pSlLevel_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                sliceEdits_[(size_t)idx].levelDb.store(plain, std::memory_order_relaxed);
            }
        }
        else if (index == pSlRev_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                sliceEdits_[(size_t)idx].reverse.store(plain >= 0.5f, std::memory_order_relaxed);
            }
        }
        else if (index == pSlLoop_)
        {
            if (!syncingSliceParams_.load(std::memory_order_acquire))
            {
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                sliceEdits_[(size_t)idx].loop.store(plain >= 0.5f, std::memory_order_relaxed);
            }
        }
        else if (index == pGridShift_)
        {
            gridShiftSyncReq_.post();
        }
        else if (index == pNormalize_)
        {
            bool cur = plain >= 0.5f;
            bool prev = prevNormalize_.exchange(cur, std::memory_order_relaxed);
            if (cur != prev)
            {
                triggerPulse(PulseNorm, 520);
                normalizeReq_.post();
            }
        }
        else if (index == pTapePlay_)
        {
            if (plain >= 0.5f)
            {
                // Mutually exclusive with PRACTICE PLAY/PAUSE & SAMPLE PLAY so they never fight each other
                if (getBool(pPracLoop_))
                {
                    set(pPracLoop_, 0.0f);
                    stopPracLoopNotifyReq_.store(true, std::memory_order_release);
                }
                if (getBool(pSamplePlay_))
                {
                    set(pSamplePlay_, 0.0f);
                    stopSamplePlayNotifyReq_.store(true, std::memory_order_release);
                }
                clearPadMuteHold_.store(true, std::memory_order_release);
                tapeAudRestart_.store(true, std::memory_order_release);
            }
        }
        else if (index == pSamplePlay_)
        {
            if (plain >= 0.5f)
            {
                // Mutually exclusive with PRACTICE PLAY/PAUSE & CAPTURE LIVE AUDITION!
                if (getBool(pPracLoop_))
                {
                    set(pPracLoop_, 0.0f);
                    stopPracLoopNotifyReq_.store(true, std::memory_order_release);
                }
                if (getBool(pTapePlay_))
                {
                    set(pTapePlay_, 0.0f);
                    stopTapePlayNotifyReq_.store(true, std::memory_order_release);
                }
                clearPadMuteHold_.store(true, std::memory_order_release);
                samplePlayRestart_.store(true, std::memory_order_release);
            }
        }
        else if (index == pTapePos_)
        {
            if (!syncingTapePos_.load(std::memory_order_acquire))
            {
                // Dragging Tape Pos (on CAPTURE waveform) unlocks any prior Bookmark or custom wing override
                pracBmLoopStart_.store(0, std::memory_order_release);
                pracBmLoopEnd_.store(0, std::memory_order_release);
                pracAlignedEnd_.store(0, std::memory_order_release);
                pracAlignedBpm_.store(0.0, std::memory_order_relaxed);
                pracInfoDirty_.store(true, std::memory_order_release);
                pracWingCustom_.store(false, std::memory_order_release);
                tapeAudRestart_.store(true, std::memory_order_release);
                tapeGrabStartDirty_.store(true, std::memory_order_release);
                if (getBool(pPracLoop_)) pracAlignReq_.store(true, std::memory_order_release);
            }
        }
        else if (index == pGrabBars_ || index == pGrabBpm_ || index == pBpmMode_)
        {
            pracInfoDirty_.store(true, std::memory_order_release);
            pracWingCustom_.store(false, std::memory_order_release);
            tapeGrabStartDirty_.store(true, std::memory_order_release);
            headerInfoDirty_.store(true, std::memory_order_release);
        }
        else if (index == pTapeGrabStart_ || index == pTapeGrabEnd_)
        {
            // Display-only Grab Window bounds: immediately snap back to true N-bar window if ever touched directly
            if (!syncingTapeWindow_.load(std::memory_order_acquire))
                tapeGrabStartDirty_.store(true, std::memory_order_release);
        }
        else if (index == pPracLoopStart_ || index == pPracLoopEnd_)
        {
            if (!syncingPracWings_.load(std::memory_order_acquire))
            {
                float sN = mpc::clamp(getNormalised(pPracLoopStart_), 0.0f, 0.985f);
                float eN = mpc::clamp(getNormalised(pPracLoopEnd_),   0.015f, 1.0f);
                if (index == pPracLoopStart_ && sN > eN - 0.015f)
                {
                    eN = std::min(1.0f, sN + 0.015f);
                    if (sN > eN - 0.015f) sN = std::max(0.0f, eN - 0.015f);
                }
                else if (index == pPracLoopEnd_ && eN < sN + 0.015f)
                {
                    sN = std::max(0.0f, eN - 0.015f);
                    if (eN < sN + 0.015f) eN = std::min(1.0f, sN + 0.015f);
                }

                // Clear any active Bookmark override and update live Practice loop bounds immediately while dragging
                pracBmLoopStart_.store(0, std::memory_order_release);
                pracBmLoopEnd_.store(0, std::memory_order_release);
                pracWingCustom_.store(true, std::memory_order_release);
                const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
                const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
                uint64_t dS = 0, dE = 0, vS = 0, vE = 0;
                if (av >= 4410)
                    resolveTapeViewAndGrab(tw, av, dS, dE, vS, vE);
                if (vE > vS + 2048)
                {
                    const double span = (double)(vE - vS);
                    uint64_t rawS = vS + (uint64_t)std::llround((double)sN * span);
                    uint64_t rawE = vS + (uint64_t)std::llround((double)eN * span);
                    if (rawE > rawS + 2048)
                    {
                        pracAlignedStart_.store(rawS, std::memory_order_release);
                        pracAlignedEnd_.store(rawE, std::memory_order_release);
                    }
                }
                pracPanKeepLen_.store(false, std::memory_order_release);
                pracWingSnapReq_.store(true, std::memory_order_release);
            }
        }
        else if (index == pPracLoopPan_)
        {
            if (!syncingPracWings_.load(std::memory_order_acquire))
            {
                const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
                const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
                if (av >= 4410)
                {
                    const float curS = mpc::clamp(getNormalised(pPracLoopStart_), 0.0f, 0.985f);
                    const float curE = mpc::clamp(getNormalised(pPracLoopEnd_),   curS + 0.015f, 1.0f);
                    const float winW = mpc::clamp(curE - curS, 0.015f, 1.0f);
                    const float panN = mpc::clamp(getNormalised(pPracLoopPan_), 0.0f, 1.0f);
                    const float newS = mpc::clamp(panN - 0.5f * winW, 0.0f, std::max(0.0f, 1.0f - winW));
                    const float newE = std::min(1.0f, newS + winW);

                    syncingPracWings_.store(true, std::memory_order_release);
                    setNormalised(pPracLoopStart_, newS);
                    setNormalised(pPracLoopEnd_,   newE);
                    syncingPracWings_.store(false, std::memory_order_release);

                    pracBmLoopStart_.store(0, std::memory_order_release);
                    pracBmLoopEnd_.store(0, std::memory_order_release);
                    pracWingCustom_.store(true, std::memory_order_release);
                    uint64_t dS = 0, dE = 0, vS = 0, vE = 0;
                    resolveTapeViewAndGrab(tw, av, dS, dE, vS, vE);
                    if (vE > vS + 2048)
                    {
                        const double span = (double)(vE - vS);
                        uint64_t rawS = vS + (uint64_t)std::llround((double)newS * span);
                        uint64_t rawE = vS + (uint64_t)std::llround((double)newE * span);
                        if (rawE > rawS + 2048)
                        {
                            pracAlignedStart_.store(rawS, std::memory_order_release);
                            pracAlignedEnd_.store(rawE, std::memory_order_release);
                        }
                    }
                    pracPanKeepLen_.store(true, std::memory_order_release);
                    pracPanUiDirty_.store(true, std::memory_order_release);
                    pracWingSnapReq_.store(true, std::memory_order_release);
                }
            }
        }
        else if (index >= pKnobReset_[0] && index <= pKnobReset_[kNumKnobResets - 1])
        {
            const int k = index - pKnobReset_[0];
            if (k >= 0 && k < kNumKnobResets)
            {
                const bool cur = plain >= 0.5f;
                const bool prev = prevKnobReset_[k].exchange(cur, std::memory_order_relaxed);
                if (cur != prev && (nowMs() - ctorMs_) > 400)
                    knobResetMask_.fetch_or(1u << (uint32_t)k, std::memory_order_release);
            }
        }
        else if (index == pPracNudgeBack_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevPracNudgeBack_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
                pracNudgeReq_.fetch_sub(1, std::memory_order_release);
        }
        else if (index == pPracNudgeFwd_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevPracNudgeFwd_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
                pracNudgeReq_.fetch_add(1, std::memory_order_release);
        }
        else if (index == pPracRestartBtn_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevPracRestartBtn_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
            {
                pracRestartReq_.store(true, std::memory_order_release);
                pracPlayEnsureReq_.store(true, std::memory_order_release);
            }
        }
        else if (index == pPracStepRun_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevPracStepRun_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
                pracStepRunReq_.store(true, std::memory_order_release);
        }
        else if (index == pTapeViewBack_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevTapeViewBack_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
                tapeViewPanReq_.fetch_sub(1, std::memory_order_release);
        }
        else if (index == pTapeViewFwd_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevTapeViewFwd_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
                tapeViewPanReq_.fetch_add(1, std::memory_order_release);
        }
        else if (index == pPracExportLoop_)
        {
            const bool cur = plain >= 0.5f;
            if (cur != prevPracExportLoop_.exchange(cur, std::memory_order_relaxed) && (nowMs() - ctorMs_) > 400)
                pracExportLoopReq_.store(true, std::memory_order_release);
        }
        else if (index >= pSampleReset_[0] && index <= pSampleReset_[kNumSampleResets - 1])
        {
            const int k = index - pSampleReset_[0];
            if (k >= 0 && k < kNumSampleResets)
            {
                const bool cur = plain >= 0.5f;
                const bool prev = prevSampleReset_[k].exchange(cur, std::memory_order_relaxed);
                if (cur != prev && (nowMs() - ctorMs_) > 400)
                    sampleResetMask_.fetch_or(1u << (uint32_t)k, std::memory_order_release);
            }
        }
        else if (index >= pChoiceStep_[0] && index <= pChoiceStep_[kNumChoiceSteps - 1])
        {
            const int k = index - pChoiceStep_[0];
            if (k >= 0 && k < kNumChoiceSteps)
            {
                const bool cur = plain >= 0.5f;
                const bool prev = prevChoiceStep_[k].exchange(cur, std::memory_order_relaxed);
                if (cur != prev && (nowMs() - ctorMs_) > 400)
                    choiceStepDelta_[k / 2].fetch_add((k & 1) ? 1 : -1, std::memory_order_acq_rel);
            }
        }
    }

    bool formatValue(int index, float plain, std::string& out) override
    {
        if (index == pBtStatus_)
        {
            out = btSink_.statusText();
            return true;
        }
        if (index == pBtArtist_)
        {
            out = btSink_.trackArtist();
            return true;
        }
        if (index == pBtPhoneVol_)
        {
            int pct = btSink_.phoneVolumePercent();
            if (pct < 0)
            {
                out.clear();
                return true;
            }
            char buf[24];
            std::snprintf(buf, sizeof(buf), "PHONE VOL %d%%", pct);
            out = buf;
            return true;
        }
        if (index == pSliceInfo_)
        {
            const int bIdx = activeBank_.load(std::memory_order_acquire);
            const SampleBank& b = banks_[bIdx];
            const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
            int sIdx = mpc::clamp(getInt(pEditSlice_) - 1, 0, std::max(0, st.count - 1));
            const float sTrim = mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f);
            const float eTrim = mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f);
            uint32_t sF = 0, eF = 0;
            resolveSliceBounds(sIdx, b, st, sTrim, eTrim, sF, eF);
            double dur = (b.sampleRate > 0 && eF > sF) ? ((double)(eF - sF) / (double)b.sampleRate) : 0.0;
            char buf[40];
            std::snprintf(buf, sizeof(buf), "SLICE %d (%s) · %.2fs", sIdx + 1, formatPadName(sIdx).c_str(), dur);
            out = std::string(buf).substr(0, 31);
            return true;
        }
        if (index == pTapeWinInfo_)
        {
            const uint64_t tw = historyTotalWritten_.load(std::memory_order_relaxed);
            const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
            static const int kBarCounts[5] = { 1, 2, 4, 8, 16 };
            const int bars = kBarCounts[mpc::clamp(getInt(pGrabBars_), 0, 4)];
            const double bpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
            if (av < 4410)
            {
                double wantSec = std::min<double>((double)kMaxGrabSeconds, (double)bars * 4.0 * (60.0 / bpm));
                char buf[40];
                std::snprintf(buf, sizeof(buf), "READY · %dB (%.1fs)", bars, wantSec);
                out = buf;
                return true;
            }
            uint64_t sAbs = 0, eAbs = 0, vS = 0, vE = 0;
            resolveTapeViewAndGrab(tw, av, sAbs, eAbs, vS, vE);
            double durSec = (double)(eAbs > sAbs ? (eAbs - sAbs) : 0) / std::max(1.0, sr_);
            int sBack = (int)std::llround((double)(tw > sAbs ? (tw - sAbs) : 0) / std::max(1.0, sr_));
            int eBack = (int)std::llround((double)(tw > eAbs ? (tw - eAbs) : 0) / std::max(1.0, sr_));
            char sTxt[16], eTxt[16], buf[48];
            if (sBack < 60) std::snprintf(sTxt, sizeof(sTxt), "-%ds", sBack);
            else std::snprintf(sTxt, sizeof(sTxt), "-%d:%02d", sBack / 60, sBack % 60);
            if (eBack <= 0) std::snprintf(eTxt, sizeof(eTxt), "LIVE");
            else if (eBack < 60) std::snprintf(eTxt, sizeof(eTxt), "-%ds", eBack);
            else std::snprintf(eTxt, sizeof(eTxt), "-%d:%02d", eBack / 60, eBack % 60);
            std::snprintf(buf, sizeof(buf), "WIN %s -> %s (%.1fs)", sTxt, eTxt, durSec);
            out = std::string(buf).substr(0, 31);
            return true;
        }
        if (index == pExportDrive_)
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            out = cachedDriveLabel_;
            return true;
        }
        if (index == pKitCountInfo_)
        {
            int cnt = 0;
            {
                std::lock_guard<std::mutex> lk(kitMu_);
                cnt = activeKitPadCount_;
            }
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d / 64 PADS", cnt);
            out = buf;
            return true;
        }
        if (index == pHeaderInfo_)
        {
            int64_t flashUntil = flashUntilMs_.load(std::memory_order_relaxed);
            if (flashUntil > nowMs())
            {
                std::lock_guard<std::mutex> lk(flashMu_);
                out = flashText_;
                return true;
            }
            static const int kBarCounts[5] = { 1, 2, 4, 8, 16 };
            int bars = kBarCounts[mpc::clamp(getInt(pGrabBars_), 0, 4)];
            double bpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
            int nSlices = sliceCountFromChoice(getInt(pSlices_));
            char buf[40];
            std::snprintf(buf, sizeof(buf), "%dB · %.1f BPM · %d SLICES", bars, bpm, nSlices);
            out = buf;
            return true;
        }
        if (index == pHistInfo_)
        {
            uint64_t frames = historyTotalWritten_.load(std::memory_order_relaxed);
            uint64_t avail = std::min<uint64_t>(frames, (uint64_t)historyCapFrames_);
            int sec = (int)(avail / (uint64_t)std::max(1.0, sr_));
            int mm = sec / 60;
            int ss = sec % 60;
            bool recEnabled = getBool(pRecBuf_);
            bool rec = recEnabled && isRecordingHistory_.load(std::memory_order_relaxed);
            const char* tag = !recEnabled ? "OFF" : (rec ? "REC" : "PAUSED");
            char buf[32];
            const int minutes = historyCapFrames_ ? (int)std::lround(historyCapFrames_ / (60.0 * sr_)) : kHistorySeconds / 60;
            std::snprintf(buf, sizeof(buf), "%s %d:%02d/%dm", tag, mm, ss, minutes);
            out = buf;
            return true;
        }
        if (index == pTapePos_)
        {
            uint64_t frames = historyTotalWritten_.load(std::memory_order_relaxed);
            uint64_t avail = std::min<uint64_t>(frames, (uint64_t)historyCapFrames_);
            if (avail < 4410)
            {
                out = "LIVE";
                return true;
            }
            uint64_t sAbs = 0, eAbs = 0, vS = 0, vE = 0;
            resolveTapeViewAndGrab(frames, avail, sAbs, eAbs, vS, vE);
            float p = mpc::clamp(plain, 0.0f, 1.0f);
            if (vE >= frames && p >= 0.992f)
            {
                out = "LIVE";
                return true;
            }
            int secBack = (int)std::llround((double)(frames > sAbs ? (frames - sAbs) : 0) / std::max(1.0, sr_));
            char buf[24];
            if (secBack <= 0) out = "LIVE";
            else if (secBack < 60) { std::snprintf(buf, sizeof(buf), "-%ds", secBack); out = buf; }
            else { std::snprintf(buf, sizeof(buf), "-%d:%02d", secBack / 60, secBack % 60); out = buf; }
            return true;
        }
        if (index == pGrabBpm_)
        {
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%.1f BPM", (double)plain);
            out = buf;
            return true;
        }
        if (index == pEditSlice_)
        {
            int sNum = mpc::clamp((int)std::lround(plain), 1, kMaxSlices);
            char buf[24];
            std::snprintf(buf, sizeof(buf), "S%d (%s)", sNum, formatPadName(sNum - 1).c_str());
            out = buf;
            return true;
        }
        if (index == pTargetPad_)
        {
            out = formatPadName(mpc::clamp((int)std::lround(plain) - 1, 0, kMaxSlices - 1));
            return true;
        }
        if (index == pExportPreview_)
        {
            out = formatExportPreviewText();
            return true;
        }
        if (index == pExportKitInfo_)
        {
            out = formatExportKitInfoText();
            return true;
        }
        if (index == pSlStart_ || index == pSlEnd_)
        {
            const int bIdx = activeBank_.load(std::memory_order_acquire);
            const SampleBank& b = banks_[bIdx];
            double dur = b.sampleRate > 0 ? ((double)b.numFrames / (double)b.sampleRate) : 1.0;
            double sec = (double)mpc::clamp(plain, 0.0f, 1.0f) * dur;
            int sNum = mpc::clamp(getInt(pEditSlice_), 1, kMaxSlices);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "S%d %.2fs", sNum, sec);
            out = buf;
            return true;
        }
        if (index == pLookback_)
        {
            int sec = (int)std::lround(plain);
            char buf[32];
            if (sec < 60) std::snprintf(buf, sizeof(buf), "%ds ago", sec);
            else std::snprintf(buf, sizeof(buf), "%d:%02d", sec / 60, sec % 60);
            out = buf;
            return true;
        }
        if (index == pPracSpeed_ || index == pPracStepTgt_)
        {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", (int)std::lround(plain));
            out = buf;
            return true;
        }
        if (index == pPracPitch_)
        {
            int stVal = (int)std::lround(plain);
            char buf[16];
            if (stVal > 0) std::snprintf(buf, sizeof(buf), "+%d st", stVal);
            else std::snprintf(buf, sizeof(buf), "%d st", stVal);
            out = buf;
            return true;
        }
        if (index == pPracFine_)
        {
            int ctVal = (int)std::lround(plain);
            char buf[16];
            if (ctVal > 0) std::snprintf(buf, sizeof(buf), "+%d ct", ctVal);
            else std::snprintf(buf, sizeof(buf), "%d ct", ctVal);
            out = buf;
            return true;
        }
        if (index == pPitch_)
        {
            char buf[16];
            if (plain > 0.05f) std::snprintf(buf, sizeof(buf), "+%.1f st", plain);
            else std::snprintf(buf, sizeof(buf), "%.1f st", (std::fabs(plain) < 0.05f ? 0.0f : plain));
            out = buf;
            return true;
        }
        if (index == pFine_)
        {
            int ctVal = (int)std::lround(plain);
            char buf[16];
            if (ctVal > 0) std::snprintf(buf, sizeof(buf), "+%d ct", ctVal);
            else std::snprintf(buf, sizeof(buf), "%d ct", ctVal);
            out = buf;
            return true;
        }
        if (index == pSampleInfo_)
        {
            const int bIdx = activeBank_.load(std::memory_order_acquire);
            const SampleBank& b = banks_[bIdx];
            const double dur = (b.sampleRate > 0 && b.numFrames > 0) ? ((double)b.numFrames / (double)b.sampleRate) : 0.0;
            static constexpr const char* kStemTag[8] = {
                "", "NO VOC", "VOCALS", "NO BASS", "BASS+", "BASS+8V", "DRUMS", "NO DRM"
            };
            const int sm = getBool(pSampleRow0On_) ? mpc::clamp(getInt(pSampleStem_), 0, 7) : 0;
            char buf[40];
            if (!getBool(pSampleRow0On_))
                std::snprintf(buf, sizeof(buf), "WHOLE · TONE OFF · %.1fs", dur);
            else if (sm == 0)
                std::snprintf(buf, sizeof(buf), "WHOLE SAMPLE · %.1fs", dur);
            else
                std::snprintf(buf, sizeof(buf), "WHOLE · %s · %.1fs", kStemTag[sm], dur);
            out = std::string(buf).substr(0, 31);
            return true;
        }
        if (index == pPracHeader_)
        {
            int64_t flashUntil = flashUntilMs_.load(std::memory_order_relaxed);
            if (flashUntil > nowMs())
            {
                std::lock_guard<std::mutex> lk(flashMu_);
                out = flashText_;
                return true;
            }
            out = formatPracticeHeaderText();
            return true;
        }
        if (index == pPracLength_)
        {
            out = formatPracticeLengthText();
            return true;
        }
        if (index == pPracStepInfo_)
        {
            out = formatPracticeStepInfoText();
            return true;
        }
        if (index == pPracPocketTxt_)
        {
            out = formatPracticePocketText();
            return true;
        }
        if (index == pExportCfmWhat_)
        {
            if (!getBool(pExportCfmShow_)) { out.clear(); return true; }
            std::lock_guard<std::mutex> lk(kitMu_);
            out = exportCfmWhat_.empty() ? "EXPORT COMPLETE" : exportCfmWhat_;
            return true;
        }
        if (index == pExportCfmPath_)
        {
            if (!getBool(pExportCfmShow_)) { out.clear(); return true; }
            std::lock_guard<std::mutex> lk(kitMu_);
            out = bts::exportDisplayPrefix(exportCfmPath_.substr(exportPathOffset_), 31);
            return true;
        }
        return false;
    }

    void process(mpc::ProcessContext& ctx) override
    {
        const int n = ctx.numFrames;
        if (n <= 0 || ctx.numOutputs < 2 || !ctx.outputs[0] || !ctx.outputs[1]) return;

        float* outL = ctx.outputs[0];
        float* outR = ctx.outputs[1];

        // Track host BPM for bar-synced Grab and tempo-synced Stutter
        const double bpm = (ctx.transport.valid && ctx.transport.tempoValid && ctx.transport.bpm >= 30.0 && ctx.transport.bpm <= 300.0)
            ? ctx.transport.bpm : 120.0;
        lastBpm_.store(bpm, std::memory_order_relaxed);

        // Safely detect bank swap from background Grab worker
        const int curBankIdx = activeBank_.load(std::memory_order_acquire);
        if (curBankIdx != lastAudioBank_)
        {
            for (auto& v : voices_)
            {
                if (v.active && v.bankIdx != curBankIdx)
                    v.reset();
            }
            lastAudioBank_ = curBankIdx;
        }
        audioSafeBank_.store(curBankIdx, std::memory_order_release);

        const SampleBank& bank = banks_[curBankIdx];
        const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];

        // Read block parameters
        masterSm_.setTarget(dbToLin(get(pMaster_)));
        btLevelSm_.setTarget(dbToLin(get(pBtLevel_)));
        btPhoneVolSm_.setTarget(btSink_.phoneVolumeGain());
        padLevelSm_.setTarget(dbToLin(get(pPadLevel_)));
        updateSpeakerEq(get(pBass_), get(pMid_), get(pTreble_), false);

        const int monMode = getInt(pMonMode_);     // 0=Always, 1=Duck, 2=Mute
        const int sliceMode = getInt(pSliceMode_); // 0=Grid, 1=Auto, 2=Keys
        const int playMode = getInt(pPlayMode_);   // 0=Choke, 1=Poly, 2=Gate
        const float startTrim = mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f);
        const float endTrim = mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f);
        const bool reverse = getBool(pReverse_);

        const bool smplToneOn = getBool(pSampleRow0On_);
        const bool smplFxOn   = getBool(pSampleRow1On_);
        const bool smplEnvOn  = getBool(pSampleRow2On_);

        const float pitchSemis = smplToneOn ? (get(pPitch_) + get(pFine_) * 0.01f) : 0.0f;
        const float cutoffHz = smplFxOn ? mpc::clamp(get(pCutoff_), 80.0f, (float)(sr_ * 0.45)) : 20000.0f;
        const float reso01 = smplFxOn ? mpc::clamp(get(pReso_) / 90.0f, 0.0f, 1.0f) : 0.0f;
        const float reso1 = reso01 * 0.96f;
        const float reso2 = reso01 * 0.65f;
        const float reso3 = reso01 * 0.30f;
        const float filterPreGain = 1.0f / (1.0f + reso01 * 0.55f);

        const float atkMs = smplEnvOn ? get(pAttack_) : 0.5f;
        const float decMs = smplEnvOn ? get(pDecay_)  : 4000.0f;
        const float sus01 = smplEnvOn ? (get(pSustain_) * 0.01f) : 1.0f;
        const float relMs = smplEnvOn ? get(pRelease_) : 20.0f;

        const float drive01 = smplFxOn ? (get(pDrive_) * 0.01f) : 0.0f;
        const float driveAmt = 1.0f + drive01 * 5.0f;
        // Auto-level compensation so turning Drive up adds crunch without jumping loudness
        const float driveMakeup = 1.0f / (1.0f + drive01 * 0.65f);
        const float driveNorm = drive01 > 0.001f ? (driveMakeup / mpc::dsp::fastTanh(driveAmt)) : 1.0f;

        const float lofi01 = smplFxOn ? (get(pLofi_) * 0.01f) : 0.0f;
        // Sample rate reduction factor (1.0 -> 8.0) and bit quantization levels
        const float srDiv = 1.0f + lofi01 * lofi01 * 7.0f;
        const float bitLevels = lofi01 > 0.01f ? std::pow(2.0f, 12.0f - lofi01 * 6.0f) : 0.0f;

        const bool tapeStop = getBool(pTapeStop_);
        const float tapeDecel = (float)(1.0 / (0.42 * sr_)); // stop over ~420 ms
        const bool recBufEnabled = getBool(pRecBuf_);
        const int transport = playingControl_.load(std::memory_order_acquire);
        const bool auditionOn = transport == pTapePlay_;
        const bool samplePlayOn = transport == pSamplePlay_;

        // Practice Studio block parameters
        const bool pracLoopOn = transport == pPracLoop_;
        const float pracManualSpeed = pracManualSpeedReq_.exchange(-1.0f, std::memory_order_acq_rel);
        if (pracManualSpeed > 0.0f)
        {
            stepUp_.syncManualSpeed(pracManualSpeed);
            pracActiveSpeedPct_.store(pracManualSpeed, std::memory_order_relaxed);
        }
        // v3.3: Step-Up, Gap-Drop, Metronome Click, Count-In & Drone are dormant (removed from UI);
        // hard-bypass here so saved projects from older versions never trigger hidden clicks or dropouts!
        const int pracStepModeInt = 0;
        static constexpr int kEveryN[4] = { 1, 2, 4, 8 };
        stepUp_.configure((mpc::dsp::StepUpInc)pracStepModeInt,
                          kEveryN[mpc::clamp(getInt(pPracStepEvery_), 0, 3)],
                          get(pPracStepTgt_));
        const float pracSpeedPct = mpc::clamp(get(pPracSpeed_), 50.0f, 130.0f);
        const float pracSpeedRatio = mpc::clamp(pracSpeedPct * 0.01f, 0.50f, 1.30f);

        const auto pracFocusMode = (mpc::dsp::StemFocusMode)mpc::clamp(getInt(pPracFocus_), 0, 7);
        const float pracFocusAmt = mpc::clamp(get(pPracFocusAmt_) * 0.01f, 0.0f, 1.0f);
        const float octaveUpSemis = mpc::dsp::StemFocusProcessor::modeWantsOctaveUp(pracFocusMode) ? 12.0f : 0.0f;
        const float pracPitchSemis = (float)getInt(pPracPitch_) + octaveUpSemis;
        const float pracFineCents = (float)getInt(pPracFine_);
        const auto pracGapMode = mpc::dsp::GapDropMode::Off;
        const auto pracClickMode = mpc::dsp::ClickMode::Off;
        const float pracClickLin = 0.0f;
        const int pracCountInBars = 0;
        const auto pracDroneMode = mpc::dsp::DroneMode::Off;
        const int pracPadsMode = mpc::clamp(getInt(pPracPads_), 0, 2); // 0=Chops, 1=Remote, 2=Drums

        timeStretch_.setParams(pracLoopOn ? pracSpeedRatio : 1.0f, pracPitchSemis, pracFineCents);
        stemFocus_.setParams(pracFocusMode, pracFocusAmt);
        gapDrop_.setMode(pracGapMode, 0.0f);

        // Clear pad-duck mute immediately if user tapped PLAY/PAUSE/NEXT/PREV on SPEAKER
        if (clearPadMuteHold_.exchange(false, std::memory_order_acq_rel))
            padMuteHold_ = 0;

        // Touchscreen 1-tap PLAY SLICE audition on SLICE tab (lock-free!)
        if (playSliceReq_.exchange(false, std::memory_order_acq_rel))
        {
            int sIdx = mpc::clamp(getInt(pEditSlice_) - 1, 0, std::max(0, st.count - 1));
            int trigNote = (sliceMode == 2) ? 60 : (kBaseMidiNote + sIdx);
            if (sliceMode == 2) lastTriggeredSlice_ = sIdx;
            triggerNote(trigNote, 115, curBankIdx, bank, st,
                        sliceMode, playMode, monMode, startTrim, endTrim, reverse,
                        atkMs, decMs, sus01, relMs, cutoffHz, reso1, reso2, reso3);
        }

        // Audition and Practice use the same history snapshot as their respective highlights.
        uint64_t audLoopS = 0, audLoopE = 0, audViewS = 0, audViewE = 0;
        const uint64_t written = historyTotalWritten_.load(std::memory_order_relaxed);
        const uint64_t available = std::min<uint64_t>(written, historyCapFrames_);
        if (available >= 2)
            resolveTapeViewAndGrab(written, available, audLoopS, audLoopE, audViewS, audViewE);
        uint64_t pracLoopS = audLoopS, pracLoopE = audLoopE;
        const double loopBpm = selectPracticeRange(written, available, pracLoopS, pracLoopE);
        const double effectiveBpm = loopBpm * (double)pracSpeedRatio;
        const double srcSamplesPerBeat = (60.0 / std::max(30.0, loopBpm)) * sr_;
        const double outSamplesPerBeat = (60.0 / std::max(25.0, effectiveBpm)) * sr_;
        const double pracLoopLen = (pracLoopE > pracLoopS + 2) ? (double)(pracLoopE - pracLoopS) : srcSamplesPerBeat * 4.0;
        const int pracBarsInLoop = std::max(1, (int)std::lround(pracLoopLen / std::max(1.0, srcSamplesPerBeat * 4.0)));
        const int totalPracticeLatency = timeStretch_.latencySamples() + stemFocus_.latencySamples();

        // Start or restart Locked-Region Loop Audition cleanly at audLoopS
        bool restartAud = tapeAudRestart_.exchange(false, std::memory_order_acq_rel);
        if (auditionOn && (!prevAuditionAudio_ || restartAud))
        {
            padMuteHold_ = 0;
            for (auto& v : voices_)
                if (v.active) { v.choking = true; v.stutterActive = false; v.noteHeld = false; }
            if (!prevAuditionAudio_)
                autoPausePending_.store(true, std::memory_order_release);
            if (audLoopE > audLoopS + 1)
                tapeAuditionAbs_ = (double)audLoopS;
        }
        prevAuditionAudio_ = auditionOn;

        // Start or restart Practice Loop cleanly (with Count-In & Step-Up reset!)
        bool restartPrac = pracRestartReq_.exchange(false, std::memory_order_acq_rel);
        if (pracLoopOn && (!prevPracLoopAudio_ || restartPrac))
        {
            padMuteHold_ = 0;
            if (!prevPracLoopAudio_)
                autoPausePending_.store(true, std::memory_order_release);
            if (pracLoopE > pracLoopS + 2)
                pracReadPosAbs_ = (double)pracLoopS;
            timeStretch_.reset();
            stemFocus_.reset();
            gapDrop_.reset();
            padPocket_.reset();
            stepUp_.startSession(mpc::clamp(get(pPracSpeed_), 50.0f, 130.0f));
            pracActiveSpeedPct_.store(stepUp_.currentSpeedPct(), std::memory_order_relaxed);
            pracOutElapsedSamples_ = 0;
            pracLoopWrapCount_ = 0;
            pracLastBeatIdx_ = -1;
            pracLastSubIdx_ = -1;
            pracLastBarIdx_ = -1;
            if (pracCountInBars > 0 && pracClickMode != mpc::dsp::ClickMode::Off)
            {
                pracCountInBeatsLeft_ = pracCountInBars * 4;
                pracCountInSamples_ = 0.0;
            }
            else
            {
                pracCountInBeatsLeft_ = 0;
                pracCountInSamples_ = 0.0;
            }
        }
        prevPracLoopAudio_ = pracLoopOn;

        // Start or restart Whole-Sample Audition Loop (SAMPLE page) cleanly at frame 0
        bool restartSmpl = samplePlayRestart_.exchange(false, std::memory_order_acq_rel);
        if (samplePlayOn && (!prevSamplePlayAudio_ || restartSmpl))
        {
            padMuteHold_ = 0;
            if (!prevSamplePlayAudio_)
                autoPausePending_.store(true, std::memory_order_release);
            sampleAudVoice_.reset();
            sampleAudVoice_.active = (bank.numFrames >= 2);
            sampleAudVoice_.playPos = 0.0;
            sampleAudVoice_.baseRatio = (double)std::max<uint32_t>(8000, bank.sampleRate) / std::max(1.0, sr_);
            sampleAudVoice_.env.set(atkMs, decMs, sus01, relMs);
            sampleAudVoice_.env.noteOn();
        }
        else if (!samplePlayOn && prevSamplePlayAudio_)
        {
            sampleAudVoice_.active = false;
        }
        prevSamplePlayAudio_ = samplePlayOn;

        if (samplePlayOn)
        {
            sampleAudVoice_.baseRatio = (double)std::max<uint32_t>(8000, bank.sampleRate) / std::max(1.0, sr_);
            sampleAudVoice_.env.set(atkMs, decMs, sus01, relMs);
            sampleAudVoice_.fltL1.set(cutoffHz, reso1); sampleAudVoice_.fltR1.set(cutoffHz, reso1);
            sampleAudVoice_.fltL2.set(cutoffHz, reso2); sampleAudVoice_.fltR2.set(cutoffHz, reso2);
            sampleAudVoice_.fltL3.set(cutoffHz, reso3); sampleAudVoice_.fltR3.set(cutoffHz, reso3);
        }

        const double audFadeSamples = std::max(32.0, 0.004 * sr_); // 4 ms click-free loop seam
        float blockBtPeakL = 0.0f, blockBtPeakR = 0.0f;

        const int stutterChoice = getInt(pStutter_);
        double stutterFrames = 0.0;
        if (stutterChoice > 0)
        {
            double beatFrames = (60.0 / bpm) * sr_;
            if (stutterChoice == 1) stutterFrames = beatFrames * 0.5;       // 1/8
            else if (stutterChoice == 2) stutterFrames = beatFrames * 0.25; // 1/16
            else stutterFrames = beatFrames * 0.125;                        // 1/32
            stutterFrames = std::max(128.0, stutterFrames);
        }

        // Update per-voice envelopes & 36 dB LP filter coefficients once per block
        for (auto& v : voices_)
        {
            if (!v.active) continue;
            v.env.set(atkMs, decMs, sus01, relMs);
            v.fltL1.set(cutoffHz, reso1);
            v.fltR1.set(cutoffHz, reso1);
            v.fltL2.set(cutoffHz, reso2);
            v.fltR2.set(cutoffHz, reso2);
            v.fltL3.set(cutoffHz, reso3);
            v.fltR3.set(cutoffHz, reso3);
        }

        const bool filterActive = (cutoffHz < 19200.0f || reso01 > 0.05f);
        const float chokeStep = 1.0f / std::max(1.0f, (float)(0.004 * sr_)); // 4 ms smooth choke
        double globalPitchMult = std::pow(2.0, (double)(pitchSemis + pitchBendSemis_) / 12.0);
        constexpr double droneRootHz = 110.0; // Legacy drone control is bypassed.
        const bool purgeBusy = purgeInProgress_.load(std::memory_order_acquire);

        int midiIdx = 0;
        const int64_t blockNowMs = nowMs();

        // Process in fixed <= 512-frame chunks so scratch arrays stay fixed-size & zero-alloc!
        int frameBase = 0;
        while (frameBase < n)
        {
            const int chunkN = std::min(n - frameBase, kMaxProcChunk);

            // Step A: Pull live BT stream + record full-scale uncolored audio into rolling ring
            for (int i = 0; i < chunkN; ++i)
            {
                float btL = 0.0f, btR = 0.0f;
                bool gotBt = btSink_.popFrame(btL, btR);
                btGateSm_.setTarget(gotBt ? 1.0f : 0.0f);
                float btGate = btGateSm_.process();

                const float absL = std::fabs(btL);
                const float absR = std::fabs(btR);
                if (gotBt)
                {
                    if (absL > blockBtPeakL) blockBtPeakL = absL;
                    if (absR > blockBtPeakR) blockBtPeakR = absR;
                }
                const float btAbs = std::max(absL, absR);
                if (gotBt && btAbs > 0.0018f)
                    btSignalHold_ = (int)(1.5 * sr_);
                else if (btSignalHold_ > 0)
                    --btSignalHold_;

                const bool recordingNow = !purgeBusy && recBufEnabled && gotBt && (btSignalHold_ > 0);
                isRecordingHistory_.store(recordingNow, std::memory_order_relaxed);

                if (recordingNow && historyCapFrames_ > 0)
                {
                    uint64_t w = historyTotalWritten_.load(std::memory_order_relaxed);
                    size_t idx = (size_t)(w % (uint64_t)historyCapFrames_) * 2;
                    historyBuf_[idx + 0] = floatToInt16(btL);
                    historyBuf_[idx + 1] = floatToInt16(btR);
                    historyTotalWritten_.store(w + 1, std::memory_order_release);
                }
                btBufL_[i] = btL * btGate;
                btBufR_[i] = btR * btGate;
            }

            // Step B: Render Practice Loop (stretched + focused) OR Live BT (pitched + focused)
            std::memset(pracOutL_, 0, (size_t)chunkN * sizeof(float));
            std::memset(pracOutR_, 0, (size_t)chunkN * sizeof(float));
            const double chunkStartSrcOffset = std::max(0.0, pracReadPosAbs_ - (double)pracLoopS);

            if (!purgeBusy && pracLoopOn && historyCapFrames_ > 0 && pracLoopE > pracLoopS + 2)
            {
                if (pracCountInBeatsLeft_ > 0)
                {
                    // Count-in pre-roll: keep loop audio silent while woodblock counts down to Beat 1
                    for (int i = 0; i < chunkN; ++i)
                    {
                        if (pracCountInBeatsLeft_ > 0)
                        {
                            if (pracCountInSamples_ <= 0.0)
                            {
                                const int beatInBar = ((pracCountInBars * 4 - pracCountInBeatsLeft_) % 4);
                                pracClickDrone_.triggerClick(beatInBar == 0 ? 0 : 1);
                                pracCountInSamples_ = outSamplesPerBeat;
                            }
                            pracCountInSamples_ -= 1.0;
                            if (pracCountInSamples_ <= 0.0)
                            {
                                --pracCountInBeatsLeft_;
                                if (pracCountInBeatsLeft_ == 0)
                                {
                                    pracOutElapsedSamples_ = 0;
                                    pracLoopWrapCount_ = 0;
                                    pracLastBeatIdx_ = -1;
                                    pracLastSubIdx_ = -1;
                                    pracLastBarIdx_ = -1;
                                    pracReadPosAbs_ = (double)pracLoopS;
                                }
                            }
                        }
                    }
                }
                else
                {
                    // Variable-rate read lambda with 4 ms click-free seam + Step-Up wrap hook!
                    auto fetchPrac = [&](float* dstL, float* dstR, int count) {
                        constexpr float kInv32768 = 1.0f / 32768.0f;
                        for (int k = 0; k < count; ++k)
                        {
                            if (pracReadPosAbs_ < (double)pracLoopS || pracReadPosAbs_ >= (double)pracLoopE)
                                pracReadPosAbs_ = (double)pracLoopS;
                            const uint64_t posAbs = (uint64_t)pracReadPosAbs_;
                            const size_t hIdx = (size_t)(posAbs % (uint64_t)historyCapFrames_) * 2;
                            float env = 1.0f;
                            const double dS = pracReadPosAbs_ - (double)pracLoopS;
                            const double dE = (double)pracLoopE - pracReadPosAbs_;
                            if (dS < audFadeSamples) env *= (float)(std::max(0.0, dS) / audFadeSamples);
                            if (dE < audFadeSamples) env *= (float)(std::max(0.0, dE) / audFadeSamples);
                            dstL[k] = (float)historyBuf_[hIdx + 0] * kInv32768 * env;
                            dstR[k] = (float)historyBuf_[hIdx + 1] * kInv32768 * env;
                            pracReadPosAbs_ += 1.0;
                            if (pracReadPosAbs_ >= (double)pracLoopE)
                            {
                                pracReadPosAbs_ = (double)pracLoopS;
                                ++pracLoopWrapCount_;
                                float nextSpd = pracSpeedPct;
                                if (stepUp_.onLoopComplete(nextSpd))
                                {
                                    pracActiveSpeedPct_.store(nextSpd, std::memory_order_relaxed);
                                    pracStepSpeedSyncReq_.store(nextSpd, std::memory_order_release);
                                }
                                pracStepInfoDirty_.store(true, std::memory_order_release);
                                pracBmConsumePending_.store(true, std::memory_order_release);
                            }
                        }
                    };

                    timeStretch_.processVariableRate(fetchPrac, pracOutL_, pracOutR_, chunkN);
                    stemFocus_.process(pracOutL_, pracOutR_, pracOutL_, pracOutR_, chunkN);
                }
            }
            else if (!auditionOn)
            {
                // Live Bluetooth streaming: real-time Pitch/Fine + Stem-Lite Focus (0% CPU when bypassed!)
                timeStretch_.processLive(btBufL_, btBufR_, btBufL_, btBufR_, chunkN);
                stemFocus_.process(btBufL_, btBufR_, btBufL_, btBufR_, chunkN);
            }

            // Step C: Sample-accurate MIDI dispatch, Drift-Free Beat-Locked Click/Gap-Drop, EQ, Pad Voices, Mix
            for (int i = 0; i < chunkN; ++i)
            {
                const int sampleIdx = frameBase + i;

                // Exact source-song position currently reaching the speakers (immune to speed changes & loop drift!)
                double audibleBeatInLoop = -1.0;
                if (pracLoopOn && pracCountInBeatsLeft_ == 0 && srcSamplesPerBeat > 100.0
                    && pracOutElapsedSamples_ >= (int64_t)totalPracticeLatency)
                {
                    double srcPos = chunkStartSrcOffset + (double)i * (double)pracSpeedRatio
                                  - (double)totalPracticeLatency * (double)pracSpeedRatio;
                    while (srcPos < 0.0) srcPos += pracLoopLen;
                    while (srcPos >= pracLoopLen) srcPos -= pracLoopLen;
                    audibleBeatInLoop = srcPos / srcSamplesPerBeat;
                }

                // 1. Sample-accurate MIDI dispatch
                while (midiIdx < ctx.numMidiEvents && ctx.midi[midiIdx].sampleOffset <= sampleIdx)
                {
                    const mpc::MidiEvent& ev = ctx.midi[midiIdx++];
                    if (ev.isController())
                    {
                        auto rcmd = pracMidiRemote_.handleCC(ev.controller(), ev.controllerValue(), blockNowMs);
                        if (rcmd != mpc::dsp::PracticeRemoteCmd::None)
                            pracRemoteCmd_.store((int)rcmd, std::memory_order_release);
                    }
                    else if (ev.isNoteOn())
                    {
                        if (pracPadsMode == 1) // REMOTE: 16-pad Practice Controller
                        {
                            auto rcmd = mpc::dsp::PracticeMidiRemote::handlePadRemoteNote(ev.note());
                            if (rcmd != mpc::dsp::PracticeRemoteCmd::None)
                            {
                                pracRemoteCmd_.store((int)rcmd, std::memory_order_release);
                                continue;
                            }
                        }
                        else if (pracPadsMode == 2) // DRUMS: Built-in Practice Drum Kit (zero alloc, no loop duck!)
                        {
                            pracDrums_.triggerNote(ev.note(), ev.velocity());
                            continue;
                        }
                        if (audibleBeatInLoop >= 0.0)
                        {
                            padPocket_.recordHit(audibleBeatInLoop, effectiveBpm);
                            pracPocketDirty_.store(true, std::memory_order_release);
                        }
                        triggerNote(ev.note(), ev.velocity(), curBankIdx, bank, st,
                                    sliceMode, playMode, monMode, startTrim, endTrim, reverse,
                                    atkMs, decMs, sus01, relMs, cutoffHz, reso1, reso2, reso3);
                    }
                    else if (ev.isNoteOff())
                    {
                        releaseNote(ev.note(), playMode);
                    }
                    else if (ev.isPitchBend())
                    {
                        pitchBendSemis_ = (float)ev.pitchBend() / 8192.0f * 2.0f;
                        globalPitchMult = std::pow(2.0, (double)(pitchSemis + pitchBendSemis_) / 12.0);
                    }
                    else if (ev.isAllNotesOff())
                    {
                        for (auto& v : voices_) { v.stutterActive = false; v.noteHeld = false; v.env.noteOff(); }
                    }
                }

                // 2. Drift-Free, Latency-Compensated Song-Locked Beat Clock for Gap-Drop & Smart Click
                float pL = pracOutL_[i];
                float pR = pracOutR_[i];
                if (pracLoopOn && pracCountInBeatsLeft_ == 0 && srcSamplesPerBeat > 100.0)
                {
                    if (audibleBeatInLoop >= 0.0)
                    {
                        const int beatIdx = (int)std::floor(audibleBeatInLoop);
                        const int subIdx  = (int)std::floor(audibleBeatInLoop * 2.0);
                        const int barIdx  = pracLoopWrapCount_ * pracBarsInLoop + (beatIdx / 4);

                        if (barIdx != pracLastBarIdx_)
                        {
                            pracLastBarIdx_ = barIdx;
                            gapDrop_.onNewBar(barIdx);
                        }
                        if (beatIdx != pracLastBeatIdx_)
                        {
                            pracLastBeatIdx_ = beatIdx;
                            const bool playClick = (pracClickMode == mpc::dsp::ClickMode::Quarter)
                                                || (pracClickMode == mpc::dsp::ClickMode::Eighth)
                                                || (pracClickMode == mpc::dsp::ClickMode::GapOnly && gapDrop_.isInGap());
                            if (playClick)
                                pracClickDrone_.triggerClick((beatIdx % 4) == 0 ? 0 : 1);
                        }
                        else if (subIdx != pracLastSubIdx_)
                        {
                            pracLastSubIdx_ = subIdx;
                            if (pracClickMode == mpc::dsp::ClickMode::Eighth && (subIdx & 1))
                                pracClickDrone_.triggerClick(2);
                        }
                    }
                    const float gapGain = gapDrop_.nextGain();
                    pL *= gapGain;
                    pR *= gapGain;
                    ++pracOutElapsedSamples_;
                }

                // Synthesize Beat-Locked Click + Warm Key/A440 Reference Tuning Drone
                float clkL = 0.0f, clkR = 0.0f;
                pracClickDrone_.nextSample(pracDroneMode, droneRootHz, pracClickLin, clkL, clkR);

                // 2b. Classic CAPTURE Locked-Region Loop Audition (when Practice Loop is OFF)
                float tapeL = 0.0f, tapeR = 0.0f;
                if (!purgeBusy && !pracLoopOn && auditionOn && historyCapFrames_ > 0 && audLoopE > audLoopS + 2)
                {
                    if (tapeAuditionAbs_ < (double)audLoopS || tapeAuditionAbs_ >= (double)audLoopE)
                        tapeAuditionAbs_ = (double)audLoopS;
                    uint64_t posAbs = (uint64_t)tapeAuditionAbs_;
                    size_t hIdx = (size_t)(posAbs % (uint64_t)historyCapFrames_) * 2;
                    constexpr float kInv32768 = 1.0f / 32768.0f;
                    float env = 1.0f;
                    double dStart = tapeAuditionAbs_ - (double)audLoopS;
                    double dEnd   = (double)audLoopE - tapeAuditionAbs_;
                    if (dStart < audFadeSamples) env *= (float)(std::max(0.0, dStart) / audFadeSamples);
                    if (dEnd   < audFadeSamples) env *= (float)(std::max(0.0, dEnd)   / audFadeSamples);
                    tapeL = (float)historyBuf_[hIdx + 0] * kInv32768 * env;
                    tapeR = (float)historyBuf_[hIdx + 1] * kInv32768 * env;
                    tapeAuditionAbs_ += 1.0;
                    if (tapeAuditionAbs_ >= (double)audLoopE)
                        tapeAuditionAbs_ = (double)audLoopS;
                }

                // Speaker 3-band EQ (Bass 110 Hz shelf, Mid 1 kHz peak, Treble 6 kHz shelf)
                float btL = btBufL_[i];
                float btR = btBufR_[i];
                bassEq_.process(btL, btR);
                midEq_.process(btL, btR);
                trebleEq_.process(btL, btR);

                // 3. Render sampler voices
                float padL = 0.0f, padR = 0.0f;
                bool anyPadPlaying = false;
                const int16_t* pcm = bank.interleaved.data();
                const uint32_t maxFrames = bank.numFrames;

                for (auto& v : voices_)
                {
                    if (!v.active || maxFrames < 2) continue;
                    anyPadPlaying = true;

                    if (tapeStop)
                        v.tapeSpeed = std::max(0.0f, v.tapeSpeed - tapeDecel);
                    else
                        v.tapeSpeed = std::min(1.0f, v.tapeSpeed + tapeDecel * 4.0f);

                    if (stutterFrames > 0.0 && (v.noteHeld || v.stutterActive))
                    {
                        if (!v.stutterActive)
                        {
                            v.stutterActive = true;
                            v.stutterAnchor = v.playPos;
                            v.stutterCounter = 0.0;
                            v.stutterRepeats = 0;
                        }
                        v.stutterCounter += 1.0;
                        if (v.stutterCounter >= stutterFrames)
                        {
                            v.stutterCounter -= stutterFrames;
                            ++v.stutterRepeats;
                            if (v.noteHeld || v.stutterRepeats < 4)
                            {
                                v.playPos = v.stutterAnchor;
                            }
                            else
                            {
                                v.stutterActive = false;
                                v.env.noteOff();
                            }
                        }
                    }
                    else
                    {
                        v.stutterActive = false;
                    }

                    double p = v.playPos;
                    if (p < 0.0) p = 0.0;
                    if (p >= (double)(maxFrames - 1)) p = (double)(maxFrames - 2);
                    uint32_t i0 = (uint32_t)p;
                    uint32_t i1 = i0 + 1;
                    float frac = (float)(p - (double)i0);

                    constexpr float kInv32768 = 1.0f / 32768.0f;
                    float sL = ((float)pcm[i0 * 2 + 0] + ((float)pcm[i1 * 2 + 0] - (float)pcm[i0 * 2 + 0]) * frac) * kInv32768;
                    float sR = ((float)pcm[i0 * 2 + 1] + ((float)pcm[i1 * 2 + 1] - (float)pcm[i0 * 2 + 1]) * frac) * kInv32768;

                    if (lofi01 > 0.01f)
                    {
                        v.srPhase += 1.0f;
                        if (v.srPhase >= srDiv)
                        {
                            v.srPhase -= srDiv;
                            if (bitLevels > 0.0f)
                            {
                                sL = std::round(sL * bitLevels) / bitLevels;
                                sR = std::round(sR * bitLevels) / bitLevels;
                            }
                            v.holdL = sL;
                            v.holdR = sR;
                        }
                        sL = v.holdL;
                        sR = v.holdR;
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
                        sL = v.fltL1.process(sL, mpc::dsp::SVF::Mode::Lowpass);
                        sL = v.fltL2.process(sL, mpc::dsp::SVF::Mode::Lowpass);
                        sL = v.fltL3.process(sL, mpc::dsp::SVF::Mode::Lowpass);

                        sR = v.fltR1.process(sR, mpc::dsp::SVF::Mode::Lowpass);
                        sR = v.fltR2.process(sR, mpc::dsp::SVF::Mode::Lowpass);
                        sR = v.fltR3.process(sR, mpc::dsp::SVF::Mode::Lowpass);
                    }

                    float amp = v.env.process() * v.velocity * v.sliceGain;
                    if (v.ageSamples < 64)
                        amp *= (float)v.ageSamples / 64.0f;
                    ++v.ageSamples;

                    const double endFadeSamples = std::max(32.0, 0.004 * sr_);
                    const double distToEnd = v.reverse
                        ? (v.playPos - (double)v.sliceStart)
                        : ((double)v.sliceEnd - v.playPos);
                    if (!v.loopSlice && distToEnd < endFadeSamples)
                    {
                        float ef = (float)(std::max(0.0, distToEnd) / endFadeSamples);
                        amp *= ef;
                    }

                    if (v.choking)
                    {
                        v.chokeGain -= chokeStep;
                        if (v.chokeGain <= 0.0f)
                        {
                            v.active = false;
                            continue;
                        }
                        amp *= v.chokeGain;
                    }

                    padL += sL * amp;
                    padR += sR * amp;

                    double step = v.baseRatio * globalPitchMult * (double)v.tapeSpeed;
                    bool hitEnd = false;
                    if (v.reverse)
                    {
                        v.playPos -= step;
                        if (v.playPos <= (double)v.sliceStart)
                        {
                            if (v.loopSlice && v.noteHeld) v.playPos = (double)v.sliceEnd;
                            else hitEnd = true;
                        }
                    }
                    else
                    {
                        v.playPos += step;
                        if (v.playPos >= (double)v.sliceEnd)
                        {
                            if (v.loopSlice && v.noteHeld) v.playPos = (double)v.sliceStart;
                            else hitEnd = true;
                        }
                    }

                    bool decayDone = (sus01 <= 0.005f && v.env.stage() == mpc::dsp::ADSR::Stage::Sustain);
                    if (hitEnd || decayDone || !v.env.isActive() || (tapeStop && v.tapeSpeed <= 0.0001f && !v.stutterActive))
                        v.active = false;
                }

                // 3b. Whole-Sample Audition Loop (SAMPLE page: live Pitch/Fine + Stem + Filter/Drive/Lo-Fi + Env!)
                float smplL = 0.0f, smplR = 0.0f;
                if (samplePlayOn && maxFrames >= 2 && pcm)
                {
                    if (!sampleAudVoice_.active || sampleAudVoice_.playPos < 0.0 || sampleAudVoice_.playPos >= (double)(maxFrames - 1))
                    {
                        sampleAudVoice_.active = true;
                        sampleAudVoice_.playPos = 0.0;
                        sampleAudVoice_.env.noteOn();
                    }
                    double sp = sampleAudVoice_.playPos;
                    uint32_t si0 = (uint32_t)sp;
                    uint32_t si1 = std::min<uint32_t>(si0 + 1, maxFrames - 1);
                    float sfrac = (float)(sp - (double)si0);
                    constexpr float kInv32768 = 1.0f / 32768.0f;
                    float xL = ((float)pcm[si0 * 2 + 0] + ((float)pcm[si1 * 2 + 0] - (float)pcm[si0 * 2 + 0]) * sfrac) * kInv32768;
                    float xR = ((float)pcm[si0 * 2 + 1] + ((float)pcm[si1 * 2 + 1] - (float)pcm[si0 * 2 + 1]) * sfrac) * kInv32768;

                    if (lofi01 > 0.01f)
                    {
                        sampleAudVoice_.srPhase += 1.0f;
                        if (sampleAudVoice_.srPhase >= srDiv)
                        {
                            sampleAudVoice_.srPhase -= srDiv;
                            if (bitLevels > 0.0f)
                            {
                                xL = std::round(xL * bitLevels) / bitLevels;
                                xR = std::round(xR * bitLevels) / bitLevels;
                            }
                            sampleAudVoice_.holdL = xL;
                            sampleAudVoice_.holdR = xR;
                        }
                        xL = sampleAudVoice_.holdL;
                        xR = sampleAudVoice_.holdR;
                    }
                    if (drive01 > 0.005f)
                    {
                        xL = mpc::dsp::fastTanh(xL * driveAmt) * driveNorm;
                        xR = mpc::dsp::fastTanh(xR * driveAmt) * driveNorm;
                    }
                    if (filterActive)
                    {
                        xL *= filterPreGain;
                        xR *= filterPreGain;
                        xL = sampleAudVoice_.fltL1.process(xL, mpc::dsp::SVF::Mode::Lowpass);
                        xL = sampleAudVoice_.fltL2.process(xL, mpc::dsp::SVF::Mode::Lowpass);
                        xL = sampleAudVoice_.fltL3.process(xL, mpc::dsp::SVF::Mode::Lowpass);
                        xR = sampleAudVoice_.fltR1.process(xR, mpc::dsp::SVF::Mode::Lowpass);
                        xR = sampleAudVoice_.fltR2.process(xR, mpc::dsp::SVF::Mode::Lowpass);
                        xR = sampleAudVoice_.fltR3.process(xR, mpc::dsp::SVF::Mode::Lowpass);
                    }
                    float seam = 1.0f;
                    if (sp < audFadeSamples) seam *= (float)(sp / audFadeSamples);
                    const double dEnd = (double)maxFrames - sp;
                    if (dEnd < audFadeSamples) seam *= (float)(std::max(0.0, dEnd) / audFadeSamples);
                    float sEnv = smplEnvOn ? sampleAudVoice_.env.process() : 1.0f;
                    smplL = xL * seam * sEnv;
                    smplR = xR * seam * sEnv;

                    sampleAudVoice_.playPos += sampleAudVoice_.baseRatio * globalPitchMult;
                    if (sampleAudVoice_.playPos >= (double)(maxFrames - 1))
                    {
                        sampleAudVoice_.playPos = 0.0;
                        sampleAudVoice_.env.noteOn();
                    }
                }

                // 4. Mix live BT speaker + Practice Loop + Capture Audition + Whole-Sample Play + Click/Drone + Sampler Pads -> Master
                if (padMuteHold_ > 0) --padMuteHold_;
                float monTarget = 1.0f;
                if (monMode == 2 || auditionOn || pracLoopOn || samplePlayOn) monTarget = 0.0f;
                else if (monMode == 1 && (anyPadPlaying || padMuteHold_ > 0)) monTarget = 0.0f;
                duckSm_.setTarget(monTarget);

                // CAPTURE audition & SAMPLE play duck on pads; PRACTICE LOOP stays audible under pads for finger-drumming!
                float audTarget = (!pracLoopOn && !samplePlayOn && auditionOn && !anyPadPlaying && padMuteHold_ == 0) ? 1.0f : 0.0f;
                float smplTarget = (samplePlayOn && !anyPadPlaying) ? 1.0f : 0.0f;
                auditionSm_.setTarget(audTarget);
                pracLoopSm_.setTarget(pracLoopOn ? 1.0f : 0.0f);
                samplePlaySm_.setTarget(smplTarget);

                const float btLv = btLevelSm_.process();
                const float phoneVol = btPhoneVolSm_.process();
                const float btGain = btLv * phoneVol * duckSm_.process();
                const float audGain = btLv * auditionSm_.process();
                const float pracGain = btLv * pracLoopSm_.process();
                const float smplGain = padLevelSm_.process();
                const float smplMix = smplGain * samplePlaySm_.process();
                const float padGain = smplGain;
                const float masterGain = masterSm_.process();

                float drumL = 0.0f, drumR = 0.0f;
                pracDrums_.nextSample(drumL, drumR);

                outL[sampleIdx] = softLimit((btL * btGain + pL * pracGain + tapeL * audGain + smplL * smplMix + clkL + (padL + drumL) * padGain) * masterGain);
                outR[sampleIdx] = softLimit((btR * btGain + pR * pracGain + tapeR * audGain + smplR * smplMix + clkR + (padR + drumR) * padGain) * masterGain);
            }

            frameBase += chunkN;
        }

        // Publish live BT stereo peak levels (decay smoothly when silent)
        float prevL = btPeakL_.load(std::memory_order_relaxed);
        float prevR = btPeakR_.load(std::memory_order_relaxed);
        btPeakL_.store(std::max(blockBtPeakL, prevL * 0.85f), std::memory_order_relaxed);
        btPeakR_.store(std::max(blockBtPeakR, prevR * 0.85f), std::memory_order_relaxed);

        // Publish moving playhead cursor (latency-compensated in Practice Loop!)
        if (pracLoopOn && historyCapFrames_ > 0 && audViewE > audViewS + 1)
        {
            double dispAbs = pracReadPosAbs_ - (double)totalPracticeLatency * (double)pracSpeedRatio;
            if (dispAbs < (double)pracLoopS) dispAbs += (double)(pracLoopE - pracLoopS);
            float norm = (float)mpc::clamp((dispAbs - (double)audViewS) / (double)(audViewE - audViewS), 0.0, 1.0);
            tapeAudCursorNorm_.store(norm, std::memory_order_relaxed);
        }
        else if (auditionOn && historyCapFrames_ > 0 && audViewE > audViewS + 1)
        {
            float norm = (float)mpc::clamp((tapeAuditionAbs_ - (double)audViewS) / (double)(audViewE - audViewS), 0.0, 1.0);
            tapeAudCursorNorm_.store(norm, std::memory_order_relaxed);
        }
        if (samplePlayOn && bank.numFrames >= 2)
        {
            float sNorm = (float)mpc::clamp(sampleAudVoice_.playPos / (double)bank.numFrames, 0.0, 1.0);
            sampleCursorNorm_.store(sNorm, std::memory_order_relaxed);
        }
    }

    // Save captured user sample (if any, capped to 16 MB) + slice table + per-slice edits in MPC project chunk
    void saveExtraState(std::vector<uint8_t>& out) override
    {
        // An immediate save after load must use the incoming audio even if the
        // worker has not rendered it yet. The audio callback never takes this lock.
        std::unique_lock<std::mutex> snapshot(stageMu_);
        const bool pending = stagedBankPending_.load(std::memory_order_acquire);
        const SampleBank& b = pending ? stagedBank_ : cleanBank_;
        const SliceTable& st = pending ? stagedSlices_ : slices_[activeSlice_.load(std::memory_order_acquire)];

        auto putU32 = [&](uint32_t v) {
            for (int k = 0; k < 4; ++k) out.push_back((uint8_t)(v >> (8 * k)));
        };
        auto putF32 = [&](float f) {
            uint32_t u = 0;
            std::memcpy(&u, &f, sizeof(u));
            putU32(u);
        };
        auto putStr = [&](const std::string& s) {
            uint32_t len = (uint32_t)std::min<size_t>(s.size(), 512);
            putU32(len);
            for (uint32_t k = 0; k < len; ++k) out.push_back((uint8_t)s[k]);
        };

        // Magic "BTS4" (adds Practice Studio Bookmarks after BTS3 Export Kit manifest; backward compatible with BTS1/BTS2/BTS3)
        out.push_back('B'); out.push_back('T'); out.push_back('S'); out.push_back('4');
        putU32((uint32_t)st.count);
        for (int i = 0; i < kMaxSlices; ++i)
        {
            putU32(st.slices[(size_t)i].start);
            putU32(st.slices[(size_t)i].end);
            putU32((uint32_t)st.padMap[(size_t)i]);
        }

        // Per-slice edits (64 x 5 u32s = 1280 bytes)
        for (int i = 0; i < kMaxSlices; ++i)
        {
            const auto& ed = sliceEdits_[(size_t)i];
            putF32(ed.startNorm.load(std::memory_order_relaxed));
            putF32(ed.endNorm.load(std::memory_order_relaxed));
            putF32(ed.pitchSemis.load(std::memory_order_relaxed));
            putF32(ed.levelDb.load(std::memory_order_relaxed));
            uint32_t flags = (ed.reverse.load(std::memory_order_relaxed) ? 1u : 0u)
                           | (ed.loop.load(std::memory_order_relaxed) ? 2u : 0u);
            putU32(flags);
        }

        // Only serialize user-captured BT audio (demo loop is regenerated deterministically)
        uint32_t saveFrames = (b.isUserCapture && b.numFrames > 0) ? b.numFrames : 0;
        const uint32_t kMaxSaveFrames = b.sampleRate * kMaxGrabSeconds;
        if (saveFrames > kMaxSaveFrames) saveFrames = kMaxSaveFrames;

        putU32(saveFrames);
        putU32(b.sampleRate);
        if (saveFrames > 0)
        {
            const uint8_t* raw = reinterpret_cast<const uint8_t*>(b.interleaved.data());
            size_t bytes = (size_t)saveFrames * 2 * sizeof(int16_t);
            out.insert(out.end(), raw, raw + bytes);
        }
        snapshot.unlock();

        // BTS3: Active Export Kit builder manifest (so multi-song ADD KIT survives project reload!)
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            putStr(activeKitName_);
            putStr(activeKitDir_);
            uint32_t activeCount = 0;
            for (const auto& sl : activeKitSlots_) if (sl.active) ++activeCount;
            putU32(activeCount);
            for (int p = 0; p < kMaxSlices; ++p)
            {
                const auto& sl = activeKitSlots_[(size_t)p];
                if (!sl.active) continue;
                putU32((uint32_t)p);
                putStr(sl.sampleBaseName);
                putStr(sl.wavFileName);
                putU32(sl.startFrame);
                putU32(sl.endFrame);
                putF32(sl.pitchSemis);
                putF32(sl.levelDb);
                uint32_t kflags = (sl.reverse ? 1u : 0u) | (sl.loop ? 2u : 0u) | (sl.chokeGroup ? 4u : 0u);
                putU32(kflags);
            }
        }

        // BTS4: Practice Studio A-D Bookmarks (4 slots x 20 bytes)
        {
            std::lock_guard<std::mutex> lk(pracMu_);
            for (int i = 0; i < 4; ++i)
            {
                const auto& bm = bmBank_.slot(i);
                putU32(bm.valid ? 1u : 0u);
                putU32((uint32_t)bm.barsIdx);
                putF32(bm.bpm);
                putF32(bm.speedPct);
                putF32(bm.pitchSemis);
            }
        }
    }

    void beginRecall() override
    {
        sessionRefreshAt_.store(INT64_MAX, std::memory_order_release);
        sessionDisplayDirty_.store(true, std::memory_order_release);
        transportToast_.store(-1, std::memory_order_release);
        flashUntilMs_.store(0, std::memory_order_release);
        for (auto& pulse : pulseUntilMs_) pulse.store(0, std::memory_order_release);
        for (auto* request : {&grabReq_, &resliceReq_, &flipReq_, &jumpLiveReq_, &purgeReq_,
                              &newKitReq_, &tapeZoomReq_, &undoPadReq_, &gridShiftSyncReq_, &normalizeReq_})
            request->cancel();
        playSliceReq_.store(false, std::memory_order_release);
        for (auto* request : {&editSliceReq_, &padSelectedSlice_, &targetPadSyncReq_,
                              &exportBankPadReq_, &exportBankReq_})
            request->store(-1, std::memory_order_release);
        pendingTapBpm_.store(0.0f, std::memory_order_release);
        playingControl_.store(-1, std::memory_order_release);
        bookmarkArmed_.store(false, std::memory_order_release);
        staleConfirmation_.store(true, std::memory_order_release);
        pracPlayEnsureReq_.store(false, std::memory_order_release);
        lastUserTouchMs_.store(nowMs(), std::memory_order_relaxed);
    }

    // VST snapshots include the positions of buttons and meters. The host gets
    // those exact values back; the worker repaints them from the current session.
    void refreshSessionDisplays()
    {
        auto refresh = [this](int i, float norm) {
            if (getNormalised(i) == norm) return;
            values_[(size_t)i]->store(norm, std::memory_order_relaxed);
            notifyHostParameterChanged(i);
        };
        const int playing = playingControl_.load(std::memory_order_acquire);
        for (int i : {pTapePlay_, pSamplePlay_, pPracLoop_})
            refresh(i, playing == i ? 1.0f : 0.0f);
        if (playing != pSamplePlay_) refresh(pSampleCursor_, 0.0f);
        if (playing != pTapePlay_ && playing != pPracLoop_) refresh(pTapeAudCursor_, 0.0f);
        if (staleConfirmation_.exchange(false, std::memory_order_acq_rel))
            refresh(pExportCfmShow_, 0.0f);
        refresh(pPracBmSet_, bookmarkArmed_.load(std::memory_order_acquire) ? 1.0f : 0.0f);
        refresh(pToastActive_, flashUntilMs_.load() > nowMs() ? 1.0f : 0.0f);
        for (int i = 0; i < kNumPulses; ++i)
            refresh(pPulse_[i], pulseUntilMs_[(size_t)i].load() > nowMs() ? 1.0f : 0.0f);
        const uint64_t total = historyTotalWritten_.load(std::memory_order_acquire);
        refresh(pHistFill_, historyCapFrames_ ? std::min(1.0f, (float)total / (float)historyCapFrames_) : 0.0f);
        refresh(pHistRecDot_, getBool(pRecBuf_) && isRecordingHistory_.load() ? 1.0f : 0.0f);
        refresh(pBtState_, param(pBtState_).toNormalised((float)btSink_.btState()));
        if (!total)
            for (int i : pTapeWave_) refresh(i, param(i).def);
        else
            updateTapeWaveformMeters(total, true);
        notifyHostParameterChanged(pHistInfo_);
    }

    void loadExtraState(const uint8_t* data, size_t size) override
    {
        syncActionButtons();
        exportArmed_.store(false, std::memory_order_release);
        pracBmTapReq_.store(-1, std::memory_order_release);
        btSink_.setPairMode(false);
        btSink_.setEnabled(getBool(pBtActive_));
        headerInfoDirty_.store(true, std::memory_order_release);
        exportInfoDirty_.store(true, std::memory_order_release);
        pracInfoDirty_.store(true, std::memory_order_release);
        pracManualSpeedReq_.store(get(pPracSpeed_), std::memory_order_release);
        // Let the host finish its initial repaint before live meters take over.
        sessionRefreshAt_.store(nowMs() + 150, std::memory_order_release);
        if (!data || size < 16) return;
        const bool isV1 = (std::memcmp(data, "BTS1", 4) == 0);
        const bool isV2 = (std::memcmp(data, "BTS2", 4) == 0);
        const bool isV3 = (std::memcmp(data, "BTS3", 4) == 0);
        const bool isV4 = (std::memcmp(data, "BTS4", 4) == 0);
        if (!isV1 && !isV2 && !isV3 && !isV4) return;
        size_t pos = 4;
        auto getU32 = [&](uint32_t& v) -> bool {
            if (pos + 4 > size) return false;
            v = 0;
            for (int k = 0; k < 4; ++k) v |= (uint32_t)data[pos + (size_t)k] << (8 * k);
            pos += 4;
            return true;
        };
        auto getF32 = [&](float& f) -> bool {
            uint32_t u = 0;
            if (!getU32(u)) return false;
            std::memcpy(&f, &u, sizeof(f));
            return true;
        };
        auto getStr = [&](std::string& s) -> bool {
            uint32_t len = 0;
            if (!getU32(len) || len > 512 || pos + len > size) return false;
            s.assign(reinterpret_cast<const char*>(data + pos), len);
            pos += len;
            return true;
        };

        SliceTable st;
        uint32_t cnt = 16;
        if (!getU32(cnt)) return;
        st.count = mpc::clamp((int)cnt, 1, kMaxSlices);
        for (int i = 0; i < kMaxSlices; ++i)
        {
            uint32_t s = 0, e = 0, m = (uint32_t)i;
            if (!getU32(s) || !getU32(e) || !getU32(m)) return;
            st.slices[(size_t)i] = { s, e };
            st.padMap[(size_t)i] = mpc::clamp((int)m, 0, kMaxSlices - 1);
        }

        if (isV2 || isV3 || isV4)
        {
            for (int i = 0; i < kMaxSlices; ++i)
            {
                float sn = -1.0f, en = -1.0f, pit = 0.0f, lvl = 0.0f;
                uint32_t flags = 0;
                if (!getF32(sn) || !getF32(en) || !getF32(pit) || !getF32(lvl) || !getU32(flags))
                    return;
                auto& ed = sliceEdits_[(size_t)i];
                ed.startNorm.store(sn, std::memory_order_relaxed);
                ed.endNorm.store(en, std::memory_order_relaxed);
                ed.pitchSemis.store(pit, std::memory_order_relaxed);
                ed.levelDb.store(lvl, std::memory_order_relaxed);
                ed.reverse.store((flags & 1u) != 0, std::memory_order_relaxed);
                ed.loop.store((flags & 2u) != 0, std::memory_order_relaxed);
            }
        }

        uint32_t frames = 0, sr = 44100;
        if (!getU32(frames) || !getU32(sr)) return;

        SampleBank b;
        if (sr >= 8000 && sr <= 192000) b.sampleRate = sr;
        bool hasAudio = false;
        if (frames > 0)
        {
            if (sr < 8000 || sr > 192000 || frames > sr * kMaxGrabSeconds ||
                frames > (size - pos) / (2 * sizeof(int16_t))) return;
            size_t bytes = (size_t)frames * 2 * sizeof(int16_t);
            b.interleaved.resize((size_t)frames * 2);
            std::memcpy(b.interleaved.data(), data + pos, bytes);
            pos += bytes;
            b.numFrames = frames;
            b.isUserCapture = true;
            hasAudio = true;
        }

        if ((isV3 || isV4) && pos < size)
        {
            std::string kName, kDir;
            uint32_t kCnt = 0;
            if (getStr(kName) && getStr(kDir) && getU32(kCnt) && kCnt <= (uint32_t)kMaxSlices)
            {
                std::array<bts::KitPadSlot, 64> loadedSlots{};
                int loadedPads = 0;
                bool ok = true;
                for (uint32_t i = 0; i < kCnt; ++i)
                {
                    uint32_t padIdx = 0, sF = 0, eF = 0, kflags = 0;
                    float pit = 0.0f, lvl = 0.0f;
                    std::string sBase, wFile;
                    if (!getU32(padIdx) || !getStr(sBase) || !getStr(wFile)
                        || !getU32(sF) || !getU32(eF) || !getF32(pit) || !getF32(lvl) || !getU32(kflags))
                    {
                        ok = false;
                        break;
                    }
                    if (padIdx < (uint32_t)kMaxSlices)
                    {
                        auto& dst = loadedSlots[(size_t)padIdx];
                        dst.active = true;
                        dst.sampleBaseName = std::move(sBase);
                        dst.wavFileName = std::move(wFile);
                        dst.startFrame = sF;
                        dst.endFrame = eF;
                        dst.pitchSemis = pit;
                        dst.levelDb = lvl;
                        dst.reverse = (kflags & 1u) != 0;
                        dst.loop = (kflags & 2u) != 0;
                        dst.chokeGroup = (kflags & 4u) != 0;
                        ++loadedPads;
                    }
                }
                if (ok)
                {
                    std::lock_guard<std::mutex> lk(kitMu_);
                    activeKitName_ = std::move(kName);
                    activeKitDir_ = std::move(kDir);
                    activeKitSlots_ = std::move(loadedSlots);
                    activeKitPadCount_ = loadedPads;
                    padCellsDirty_.store(true, std::memory_order_release);
                    exportInfoDirty_.store(true, std::memory_order_release);
                }
            }
        }

        if (isV4 && pos + 4 * 20 <= size)
        {
            std::lock_guard<std::mutex> lk(pracMu_);
            bmBank_.clearAll();
            for (int i = 0; i < 4; ++i)
            {
                uint32_t vFlag = 0, bIdx = 2;
                float bBpm = 120.0f, bSpd = 100.0f, bPit = 0.0f;
                if (!getU32(vFlag) || !getU32(bIdx) || !getF32(bBpm) || !getF32(bSpd) || !getF32(bPit)) break;
                if (vFlag && frames > 0)
                    bmBank_.store(i, 0, (uint64_t)frames, (int)bIdx, bBpm, bSpd, bPit);
            }
            pracInfoDirty_.store(true, std::memory_order_release);
        }

        std::lock_guard<std::mutex> lk(stageMu_);
        stagedBank_ = std::move(b);
        stagedHasAudio_ = hasAudio;
        stagedSlices_ = st;
        stagedBankPending_.store(true, std::memory_order_release);
    }

private:
    enum PulseId : int
    {
        PulseGrab = 0,
        PulseExport,
        PulseTap,
        PulseFlip,
        PulseNorm,
        PulsePrev,
        PulsePlay,
        PulseNext,
        PulseLive,
        PulsePurge,
        PulseNewKit,
        PulsePlaySlice,
        PulseUndo,
        kNumPulses
    };

    static mpc::PluginInfo makeInfo()
    {
        mpc::PluginInfo info;
        info.name         = "BT Sampler";
        info.vendor       = "Vellum";
        info.uniqueId     = MPC_FOURCC('V','Q','6','E');
        info.version      = 3400;
        info.isInstrument = true;
        info.numInputs    = 0;
        info.numOutputs   = 2;
        info.wantsMidi    = true;
        info.sendsMidi    = false;
        return info;
    }

    static int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static std::string formatPadName(int padIdx)
    {
        padIdx = mpc::clamp(padIdx, 0, kMaxSlices - 1);
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%c%02d", 'A' + (padIdx / 16), (padIdx % 16) + 1);
        return buf;
    }

    std::string formatExportPreviewText() const
    {
        const int mode = getInt(pExportMode_);     // 0=Kit(Grab), 1=Pad, 2=Full
        const int target = getInt(pExportTarget_); // 0=New Kit, 1=Add Kit, 2=WAV Only
        const int bpmInt = mpc::clamp((int)std::lround(get(pGrabBpm_)), 40, 240);
        std::string tok = bts::sanitizeFileToken(btSink_.trackTitle(), 14);
        if (tok.empty()) tok = "bt";

        char buf[48];
        if (mode == 2)
        {
            std::snprintf(buf, sizeof(buf), "%s_%dbpm_Full.wav", tok.c_str(), bpmInt);
            return std::string(buf).substr(0, 31);
        }
        if (target == 1) // Add Kit
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            if (!activeKitName_.empty())
            {
                std::snprintf(buf, sizeof(buf), "+ %s.xpm", activeKitName_.c_str());
                return std::string(buf).substr(0, 31);
            }
        }
        if (target == 2) // WAV Only
        {
            if (mode == 1)
            {
                int sNum = mpc::clamp(getInt(pEditSlice_), 1, kMaxSlices);
                std::snprintf(buf, sizeof(buf), "%s_%dbpm_S%02d.wav", tok.c_str(), bpmInt, sNum);
            }
            else
            {
                std::snprintf(buf, sizeof(buf), "%s_%dbpm.wav", tok.c_str(), bpmInt);
            }
            return std::string(buf).substr(0, 31);
        }
        // New Kit (.xpm + .wav)
        std::snprintf(buf, sizeof(buf), "%s_%dbpm.xpm", tok.c_str(), bpmInt);
        return std::string(buf).substr(0, 31);
    }

    std::string formatExportKitInfoText() const
    {
        const int mode = getInt(pExportMode_);     // 0=Kit, 1=Pad, 2=Full
        const int target = getInt(pExportTarget_); // 0=New Kit, 1=Add Kit, 2=WAV
        const bool fullGrab = (getInt(pPadAudioMode_) == 0);
        const int padIdx = mpc::clamp(getInt(pTargetPad_) - 1, 0, kMaxSlices - 1);
        const int sNum = mpc::clamp(getInt(pEditSlice_), 1, kMaxSlices);
        const int nSl = sliceCountFromChoice(getInt(pSlices_));
        char buf[48];
        if (mode == 2)
        {
            uint64_t frames = historyTotalWritten_.load(std::memory_order_relaxed);
            uint64_t avail = std::min<uint64_t>(frames, (uint64_t)historyCapFrames_);
            int sec = (int)(avail / (uint64_t)std::max(1.0, sr_));
            std::snprintf(buf, sizeof(buf), "BUFFER WAV (%d:%02d)", sec / 60, sec % 60);
            return std::string(buf).substr(0, 31);
        }
        int kitCount = 0;
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            kitCount = activeKitPadCount_;
        }
        if (mode == 1)
        {
            if (target == 2)
                std::snprintf(buf, sizeof(buf), "S%d WAV (%s)", sNum, fullGrab ? "FULL GRAB" : "TRIM");
            else if (target == 1 && kitCount > 0)
                std::snprintf(buf, sizeof(buf), "S%d->%s (%d IN KIT)", sNum, formatPadName(padIdx).c_str(), kitCount);
            else
                std::snprintf(buf, sizeof(buf), "S%d -> PAD %s (%s)", sNum, formatPadName(padIdx).c_str(), fullGrab ? "FULL" : "TRIM");
            return std::string(buf).substr(0, 31);
        }
        int endPad = std::min(kMaxSlices - 1, padIdx + nSl - 1);
        if (target == 2)
            std::snprintf(buf, sizeof(buf), "GRAB WAV (%s)", fullGrab ? "FULL" : "STEMS");
        else
            std::snprintf(buf, sizeof(buf), "%d SL -> %s..%s (%s)", nSl,
                          formatPadName(padIdx).c_str(), formatPadName(endPad).c_str(),
                          fullGrab ? "FULL" : "TRIM");
        return std::string(buf).substr(0, 31);
    }

    void triggerPulse(PulseId id, int durationMs)
    {
        if (nowMs() - ctorMs_ <= 400) return; // let the host initialize the interface first
        pulseUntilMs_[(size_t)id].store(nowMs() + durationMs, std::memory_order_release);
    }

    void flashStatus(const std::string& msg, int durationMs = 2500)
    {
        {
            std::lock_guard<std::mutex> lk(flashMu_);
            flashText_ = msg;
        }
        flashUntilMs_.store(nowMs() + durationMs, std::memory_order_release);
        flashSeq_.fetch_add(1, std::memory_order_release);
    }

    void initDefaultSliceTables()
    {
        for (int b = 0; b < 2; ++b)
        {
            slices_[b].count = 16;
            for (int i = 0; i < kMaxSlices; ++i) slices_[b].padMap[(size_t)i] = i;
        }
    }

    void initPrograms()
    {
        // Order matches constructor parameter indices 0..35.
        // Clean Boombox & 12-Bit Crunch default to 4B · 16 Grid (= 1 pad per beat, Beat-1 downbeat-locked!).
        // Clean workflow programs keep legacy hidden FX bypassed (Cut=20k, Res=0, Drv=0, LoFi=0, Sus=100%, Dec=4000)
        // so auditioned slices match exported MPC Drum Programs (.xpm) 1:1.
        // "12-Bit Crunch" models the Akai S950's 12-bit grit, warm saturation, and steep 36 dB LP roll-off
        // WITHOUT detuning Pitch or altering BPM (Pitch=0 st).
        //                                       Mast BT  Bas  Trb  BEn Pair Ply Nxt  Pad  St  Hi Mon  Bars Lbk Grb Exp  SlMd Slc Sns Flp  PlMd Str End  Rev   Pit Fine Cut    Res  Atk  Dec   Sus  Rel  Drv LoF Tap Stt
        addProgram("Clean Boombox",             { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   2,   0,  0,  0,   0,   1,  50, 0,   0,   0,  100, 0,    0,  0,   20000, 0,   1,   4000, 100, 20,  0,  0,  0,  0 });
        addProgram("12-Bit Crunch",            { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   2,   0,  0,  0,   0,   1,  50, 0,   0,   0,  100, 0,    0,  0,    6800, 16,  1,   4000, 100, 20, 22, 38,  0,  0 });
        addProgram("8B · 16 Half-Bar",          { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   3,   0,  0,  0,   0,   1,  50, 0,   0,   0,  100, 0,    0,  0,   20000, 0,   1,   4000, 100, 20,  0,  0,  0,  0 });
        addProgram("4B · 16 Auto Chop",         { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   2,   0,  0,  0,   1,   1,  55, 0,   0,   0,  100, 0,    0,  0,   20000, 0,   1,   4000, 100, 20,  0,  0,  0,  0 });
        addProgram("2B · 8 Quick Chop",         { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   1,   0,  0,  0,   0,   0,  50, 0,   0,   0,  100, 0,    0,  0,   20000, 0,   1,   4000, 100, 20,  0,  0,  0,  0 });
        addProgram("16B · 32 Long Loop",        { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   4,   0,  0,  0,   0,   2,  50, 0,   0,   0,  100, 0,    0,  0,   20000, 0,   1,   4000, 100, 20,  0,  0,  0,  0 });
        addProgram("One-Shot Pad Hunt",         { 0,   0,  0,   0,   1,  0,   0,  0,   0,   0,  0, 1,   2,   0,  0,  0,   1,   1,  65, 0,   1,   0,  100, 0,    0,  0,   20000, 0,   1,   4000, 100, 20,  0,  0,  0,  0 });
    }

    // Recompute [sliceZoomStartFrame_, sliceZoomEndFrame_] around the selected slice (+/- 18% context)
    void recomputeSliceZoomWindow(const SampleBank& bank, int sliceIdx, uint32_t sF, uint32_t eF)
    {
        (void)sliceIdx;
        if (bank.numFrames < 64)
        {
            sliceZoomStartFrame_.store(0, std::memory_order_release);
            sliceZoomEndFrame_.store(bank.numFrames, std::memory_order_release);
            return;
        }
        uint32_t len = (eF > sF) ? (eF - sF) : std::max<uint32_t>(64, bank.numFrames / 16);
        uint32_t pad = std::max<uint32_t>((uint32_t)((double)len * 0.22),
                                          (uint32_t)std::llround(0.045 * (double)std::max<uint32_t>(8000, bank.sampleRate)));
        uint32_t zS = (sF > pad) ? (sF - pad) : 0u;
        uint32_t zE = std::min<uint32_t>(bank.numFrames, eF + pad);
        if (zE <= zS + 64) { zS = 0; zE = bank.numFrames; }
        sliceZoomStartFrame_.store(zS, std::memory_order_release);
        sliceZoomEndFrame_.store(zE, std::memory_order_release);
    }

    // Compute high-resolution 96-bar peak envelope mapped to 0.5..1.0 for crisp transient visibility on SLICE
    // Honors VIEW mode: ALL (0..numFrames) or ZOOM (sliceZoomStartFrame_..sliceZoomEndFrame_)!
    void updateWaveformMeters(const SampleBank& bank, bool notifyHost)
    {
        if (bank.numFrames < (uint32_t)kWaveBars || bank.interleaved.empty())
        {
            for (int b = 0; b < kWaveBars; ++b)
            {
                setNormalised(pWave_[b], 0.515f);
                if (notifyHost) notifyHostParameterChanged(pWave_[b]);
            }
            return;
        }
        uint32_t viewS = 0;
        uint32_t viewE = bank.numFrames;
        if (getInt(pSliceZoom_) == 1)
        {
            uint32_t zS = sliceZoomStartFrame_.load(std::memory_order_acquire);
            uint32_t zE = sliceZoomEndFrame_.load(std::memory_order_acquire);
            if (zE > zS + (uint32_t)kWaveBars && zE <= bank.numFrames)
            {
                viewS = zS;
                viewE = zE;
            }
        }
        const uint32_t span = viewE - viewS;
        float peaks[kWaveBars]{};
        float maxPeak = 0.001f;
        for (int b = 0; b < kWaveBars; ++b)
        {
            uint32_t s = viewS + (uint32_t)(((uint64_t)b * span) / (uint64_t)kWaveBars);
            uint32_t e = viewS + (uint32_t)(((uint64_t)(b + 1) * span) / (uint64_t)kWaveBars);
            if (e <= s) e = std::min(bank.numFrames, s + 1);
            uint32_t step = std::max<uint32_t>(1, (e - s) / 160);
            float pk = 0.0f;
            for (uint32_t i = s; i < e; i += step)
            {
                float l = std::fabs((float)bank.interleaved[(size_t)i * 2 + 0]) * (1.0f / 32768.0f);
                float r = std::fabs((float)bank.interleaved[(size_t)i * 2 + 1]) * (1.0f / 32768.0f);
                float v = l > r ? l : r;
                if (v > pk) pk = v;
            }
            peaks[b] = pk;
            if (pk > maxPeak) maxPeak = pk;
        }
        for (int b = 0; b < kWaveBars; ++b)
        {
            // Sharp transient curve (pow 0.78, low floor 0.02) so drum hits & quiet pauses pop visually!
            float mag = mpc::clamp(std::pow(peaks[b] / maxPeak, 0.78f), 0.02f, 1.0f);
            float norm = 0.5f + 0.5f * mag;
            setNormalised(pWave_[b], norm);
            if (notifyHost) notifyHostParameterChanged(pWave_[b]);
        }
        if (notifyHost) notifyHostParameterChanged(pSampleInfo_);
    }

    void resetAllSliceEdits()
    {
        for (auto& se : sliceEdits_) se.reset();
    }

    // Current Grid Shift expressed as a normalized fraction of total sample length
    float currentGridShiftNorm() const
    {
        const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
        if (st.count <= 0) return 0.0f;
        return (get(pGridShift_) * 0.01f) / (float)st.count;
    }

    // Resolve effective [startFrame, endFrame] for a slice (Grid Shift ALWAYS shifts BOTH Start & End
    // across every slice - including custom-edited slices - so the entire grid stays locked together!)
    void resolveSliceBounds(int sliceIdx, const SampleBank& bank, const SliceTable& st,
                            float startTrim, float endTrim, uint32_t& outStart, uint32_t& outEnd) const
    {
        sliceIdx = mpc::clamp(sliceIdx, 0, kMaxSlices - 1);
        const uint32_t total = bank.numFrames;
        if (total < 64) { outStart = 0; outEnd = total; return; }

        const AtomicSliceEdit& ed = sliceEdits_[(size_t)sliceIdx];
        float customS = ed.startNorm.load(std::memory_order_relaxed);
        float customE = ed.endNorm.load(std::memory_order_relaxed);

        const SliceDef& sl = st.slices[(size_t)sliceIdx];
        uint32_t baseS = (customS >= 0.0f) ? (uint32_t)std::llround((double)customS * (double)(total - 2)) : sl.start;
        uint32_t baseE = (customE >= 0.0f) ? (uint32_t)std::llround((double)customE * (double)(total - 2)) : sl.end;

        // Apply Grid Shift (-50% .. +50% of one slice length) uniformly to BOTH Start and End!
        float gShift = get(pGridShift_) * 0.01f;
        if (std::fabs(gShift) > 0.001f && st.count > 0)
        {
            int64_t sliceLen = (int64_t)(total / (uint32_t)st.count);
            int64_t delta = (int64_t)std::llround((double)sliceLen * (double)gShift);
            baseS = (uint32_t)mpc::clamp<int64_t>((int64_t)baseS + delta, 0, (int64_t)total - 64);
            baseE = (uint32_t)mpc::clamp<int64_t>((int64_t)baseE + delta, (int64_t)baseS + 64, (int64_t)total - 2);
        }
        if (baseE <= baseS + 32) baseE = std::min<uint32_t>(total - 2, baseS + std::max<uint32_t>(64, total / 16));

        // Apply global Start/End trim only when slice hasn't been custom-edited on EDIT page
        if (customS < 0.0f && customE < 0.0f)
        {
            uint32_t rawLen = baseE - baseS;
            outStart = baseS + (uint32_t)((float)rawLen * startTrim);
            outEnd   = baseS + (uint32_t)((float)rawLen * std::max(startTrim + 0.02f, endTrim));
        }
        else
        {
            outStart = baseS;
            outEnd = baseE;
        }
        if (outEnd > total - 2) outEnd = total - 2;
        if (outStart >= outEnd) outStart = (outEnd > 32) ? (outEnd - 32) : 0;

        // Always-on +/- 3 ms zero-crossing polish on custom/shifted boundaries so slices never click
        if (!bank.interleaved.empty() && total > 256)
        {
            const uint32_t zcRad = std::max<uint32_t>(24, (bank.sampleRate * 3u) / 1000u);
            if (outStart > 0 && outStart + zcRad + 16 < outEnd)
                outStart = bts::snapFrameToZeroCrossing(bank.interleaved.data(), total, outStart, zcRad);
            if (outEnd < total - 2 && outEnd > outStart + zcRad + 16)
                outEnd = bts::snapFrameToZeroCrossing(bank.interleaved.data(), total, outEnd, zcRad);
        }
    }

    // Publish normalized positions (0..1) of all passive chop boundaries to pChop_[0..30]
    // Unused slots are set to 0.0 so NonZero/Parameter hides them automatically in TUI.json!
    void updateChopMarkerParams(bool notifyHost)
    {
        const int bIdx = activeBank_.load(std::memory_order_acquire);
        const SampleBank& bank = banks_[bIdx];
        const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
        const float sTrim = mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f);
        const float eTrim = mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f);

        float vals[kChopMarkers]{};
        if (bank.numFrames > 64 && st.count > 1)
        {
            const int stride = (st.count > kChopMarkers + 1) ? 2 : 1;
            int outIdx = 0;
            for (int sl = stride; sl < st.count && outIdx < kChopMarkers; sl += stride)
            {
                uint32_t s = 0, e = 0;
                resolveSliceBounds(sl, bank, st, sTrim, eTrim, s, e);
                float norm = mpc::clamp((float)s / (float)bank.numFrames, 0.002f, 0.998f);
                vals[outIdx++] = norm;
            }
        }

        for (int m = 0; m < kChopMarkers; ++m)
        {
            if (!notifyHost || std::fabs(vals[m] - getNormalised(pChop_[m])) >= 0.001f)
            {
                setNormalised(pChop_[m], vals[m]);
                if (notifyHost) notifyHostParameterChanged(pChop_[m]);
            }
        }
    }

    // Push a slice's effective start/end/pitch/level/rev/loop into the EDIT page parameters
    void loadSliceIntoEditParams(int sliceIdx, bool notifyHost)
    {
        const int bIdx = activeBank_.load(std::memory_order_acquire);
        const SampleBank& bank = banks_[bIdx];
        const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
        sliceIdx = mpc::clamp(sliceIdx, 0, std::max(0, st.count - 1));

        const float sTrim = mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f);
        const float eTrim = mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f);
        uint32_t sF = 0, eF = 0;
        resolveSliceBounds(sliceIdx, bank, st, sTrim, eTrim, sF, eF);
        float denom = bank.numFrames > 2 ? (float)(bank.numFrames - 2) : 1.0f;
        float sNorm = mpc::clamp((float)sF / denom, 0.0f, 0.995f);
        float eNorm = mpc::clamp((float)eF / denom, 0.005f, 1.0f);

        const AtomicSliceEdit& ed = sliceEdits_[(size_t)sliceIdx];
        recomputeSliceZoomWindow(bank, sliceIdx, sF, eF);
        const uint32_t zS = sliceZoomStartFrame_.load(std::memory_order_acquire);
        const uint32_t zE = sliceZoomEndFrame_.load(std::memory_order_acquire);
        const float zDenom = (zE > zS + 2) ? (float)(zE - zS) : 1.0f;
        const float zStartNorm = mpc::clamp((float)(sF > zS ? (sF - zS) : 0u) / zDenom, 0.0f, 0.99f);
        const float zEndNorm   = mpc::clamp((float)(eF > zS ? (eF - zS) : 1u) / zDenom, zStartNorm + 0.01f, 1.0f);

        syncingSliceParams_.store(true, std::memory_order_release);
        lastSyncedSlStart_.store(sNorm, std::memory_order_relaxed);
        lastSyncedSlEnd_.store(eNorm, std::memory_order_relaxed);
        lastSyncSliceMs_.store(nowMs(), std::memory_order_relaxed);
        set(pEditSlice_,  (float)(sliceIdx + 1));
        set(pSlStart_,    sNorm);
        set(pSlEnd_,      eNorm);
        set(pZoomSlStart_, zStartNorm);
        set(pZoomSlEnd_,   zEndNorm);
        set(pSlPitch_,    ed.pitchSemis.load(std::memory_order_relaxed));
        set(pSlLevel_,    ed.levelDb.load(std::memory_order_relaxed));
        set(pSlRev_,      ed.reverse.load(std::memory_order_relaxed) ? 1.0f : 0.0f);
        set(pSlLoop_,     ed.loop.load(std::memory_order_relaxed) ? 1.0f : 0.0f);
        syncingSliceParams_.store(false, std::memory_order_release);

        if (getInt(pSliceZoom_) == 1)
            updateWaveformMeters(bank, notifyHost);

        if (notifyHost)
        {
            notifyHostParameterChanged(pEditSlice_);
            notifyHostParameterChanged(pSlStart_);
            notifyHostParameterChanged(pSlEnd_);
            notifyHostParameterChanged(pZoomSlStart_);
            notifyHostParameterChanged(pZoomSlEnd_);
            notifyHostParameterChanged(pSlPitch_);
            notifyHostParameterChanged(pSlLevel_);
            notifyHostParameterChanged(pSlRev_);
            notifyHostParameterChanged(pSlLoop_);
            notifyHostParameterChanged(pSliceInfo_);
        }
    }

    // -----------------------------------------------------------------------
    // Built-in 2-bar vintage demo loop (92 BPM) so pads work immediately on load
    // -----------------------------------------------------------------------
    static void synthesizeDemoLoop(SampleBank& bank, double sr)
    {
        const double bpm = 92.0;
        const double barSec = (60.0 / bpm) * 4.0;
        const uint32_t totalFrames = (uint32_t)std::llround(barSec * 2.0 * sr);
        bank.interleaved.assign((size_t)totalFrames * 2, 0);
        bank.numFrames = totalFrames;
        bank.sampleRate = (uint32_t)std::llround(sr);
        bank.isUserCapture = false;

        // 4 soulful Rhodes chords (Dm9 -> G13 -> Cmaj9 -> A7alt) + crisp boom-bap beat
        static const float chords[4][4] = {
            { 146.83f, 220.00f, 261.63f, 329.63f },
            { 196.00f, 246.94f, 329.63f, 349.23f },
            { 130.81f, 196.00f, 246.94f, 293.66f },
            { 110.00f, 164.81f, 207.65f, 261.63f }
        };

        uint32_t rng = 0x13579BDFu;
        auto nextNoise = [&]() -> float {
            rng = rng * 1664525u + 1013904223u;
            return ((float)(int32_t)(rng >> 9) / 4194304.0f) - 1.0f;
        };

        const double stepSec = barSec / 16.0; // 16th notes
        for (uint32_t i = 0; i < totalFrames; ++i)
        {
            double t = (double)i / sr;
            int step = (int)(t / stepSec);
            double stT = t - (double)step * stepSec;
            int chordIdx = (step / 8) & 3;
            double chT = t - (double)((step / 8) * 8) * stepSec;

            // Warm electric piano chord
            float chEnv = (float)(std::min(1.0, chT / 0.015) * std::exp(-chT * 1.4));
            float epL = 0.0f, epR = 0.0f;
            for (int v = 0; v < 4; ++v)
            {
                float f = chords[chordIdx][v];
                float ph = (float)(6.283185307 * f * t);
                float bell = std::sin(ph * 3.0f) * (float)std::exp(-chT * 12.0) * 0.25f;
                float s = (std::sin(ph) + 0.2f * std::sin(ph * 2.0f) + bell) * 0.14f * chEnv;
                float pan = 0.35f + 0.1f * (float)v;
                epL += s * (1.0f - pan);
                epR += s * pan;
            }

            // Boom-bap kick (steps 0, 7, 10, 16, 23, 26)
            int s16 = step % 16;
            float drumL = 0.0f, drumR = 0.0f;
            if (s16 == 0 || s16 == 7 || s16 == 10)
            {
                float kEnv = (float)std::exp(-stT * 14.0);
                float kFreq = 48.0f + 130.0f * (float)std::exp(-stT * 38.0);
                float kick = std::sin((float)(6.283185307 * kFreq * stT)) * kEnv * 0.55f;
                drumL += kick; drumR += kick;
            }
            // Snare (steps 4, 12)
            if (s16 == 4 || s16 == 12)
            {
                float sEnv = (float)std::exp(-stT * 18.0);
                float body = std::sin((float)(6.283185307 * 185.0 * stT)) * (float)std::exp(-stT * 28.0) * 0.28f;
                float snr = (body + nextNoise() * 0.28f * sEnv);
                drumL += snr; drumR += snr;
            }
            // Crisp closed hat on 8th notes
            if ((s16 & 1) == 0)
            {
                float hEnv = (float)std::exp(-stT * 45.0);
                float hat = nextNoise() * hEnv * 0.10f;
                drumL += hat * 0.8f; drumR += hat * 1.1f;
            }

            float l = softLimit(epL * 1.3f + drumL * 0.8f);
            float r = softLimit(epR * 1.3f + drumR * 0.8f);
            bank.interleaved[(size_t)i * 2 + 0] = floatToInt16(l);
            bank.interleaved[(size_t)i * 2 + 1] = floatToInt16(r);
        }
    }

    // -----------------------------------------------------------------------
    // Slicing algorithms (delegated to modular src/slicer.h; never run in process!)
    // -----------------------------------------------------------------------
    static int sliceCountFromChoice(int choice)
    {
        return bts::sliceCountFromChoice(choice);
    }

    void buildSlices(const SampleBank& bank, int sliceMode, int slicesChoice, float sensitivity,
                     bool flip, uint32_t flipSeed, SliceTable& out)
    {
        bts::buildSlicesFromPcm(bank.interleaved.data(), bank.numFrames, bank.sampleRate,
                                sliceMode, slicesChoice, sensitivity, flip, flipSeed, out);
    }

    void recomputeSlicesIntoInactive(int bankIdx, int sliceMode, int slicesChoice, float sense, bool flip)
    {
        int cur = activeSlice_.load(std::memory_order_acquire);
        int next = 1 - cur;
        buildSlices(banks_[bankIdx], sliceMode, slicesChoice, sense, flip, flipSeed_, slices_[next]);
        std::lock_guard<std::mutex> publish(stageMu_);
        activeSlice_.store(next, std::memory_order_release);
    }

    // -----------------------------------------------------------------------
    // Background Worker (handles Grab from RAM history, Re-Slice, Flip, WAV+XPM Export)
    // -----------------------------------------------------------------------
    void startWorkers()
    {
        btSink_.setEnabled(getBool(pBtActive_));
        btSink_.start();

        if (sampleWorkerRunning_.exchange(true)) return;
        sampleWorkerStop_.store(false, std::memory_order_release);
        sampleWorker_ = std::thread([this]() { sampleWorkerLoop(); });
    }

    void stopWorkers()
    {
        if (sampleWorkerRunning_.exchange(false))
        {
            sampleWorkerStop_.store(true, std::memory_order_release);
            if (sampleWorker_.joinable()) sampleWorker_.join();
        }
        btSink_.stop();
    }

    void handleTapTempo(int64_t tNow)
    {
        if (lastTapMs_ > 0 && (tNow - lastTapMs_) > 2200)
            tapCount_ = 0; // reset if > 2.2s since last tap
        if (lastTapMs_ > 0 && (tNow - lastTapMs_) >= 250 && (tNow - lastTapMs_) <= 2200)
        {
            double intervalMs = (double)(tNow - lastTapMs_);
            tapIntervals_[tapCount_ % 4] = intervalMs;
            ++tapCount_;
            int n = std::min(tapCount_, 4);
            double sum = 0.0;
            for (int k = 0; k < n; ++k) sum += tapIntervals_[k];
            double avgMs = sum / (double)n;
            float bpm = mpc::clamp((float)(60000.0 / avgMs), 50.0f, 200.0f);
            pendingTapBpm_.store(bpm, std::memory_order_release);
        }
        lastTapMs_ = tNow;
    }

    // Multi-band SuperFlux + Hybrid Tempogram + Ellis DP BPM & Downbeat detector
    // (delegated to modular src/bpm_detector.h -> src/dsp/beat_tracker.h; worker thread only).
    float estimateBpmFromSamples(const int16_t* interleaved, size_t numFrames,
                                 uint64_t ringStartAbs, size_t ringCapFrames, double sampleRate) const
    {
        return bts::estimateBpmFromSamples(interleaved, numFrames, ringStartAbs, ringCapFrames, sampleRate);
    }

    // Full Beat/Tempo/Downbeat analysis within a specific [startAbs, endAbs] span of the RAM buffer
    mpc::dsp::BeatAnalysisResult analyzeBpmInHistoryRange(uint64_t startAbs, uint64_t endAbs)
    {
        if (historyCapFrames_ == 0 || endAbs <= startAbs) return mpc::dsp::BeatAnalysisResult{};
        const uint64_t srInt = (uint64_t)std::llround(sr_);
        const uint64_t span = endAbs - startAbs;
        const uint64_t winFrames = std::min<uint64_t>(span, srInt * 14);
        const uint64_t s0 = endAbs - winFrames;
        return bts::analyzeBpmFromSamples(historyBuf_.data(), (size_t)winFrames, s0, historyCapFrames_, sr_);
    }

    // Estimate BPM strictly within a specific [startAbs, endAbs] span of the RAM buffer
    float estimateBpmInHistoryRange(uint64_t startAbs, uint64_t endAbs)
    {
        const auto ba = analyzeBpmInHistoryRange(startAbs, endAbs);
        if (!ba.valid || ba.bpm < 50.0f) return 0.0f;
        return mpc::clamp((float)(std::round((double)ba.bpm * 10.0) * 0.1), 50.0f, 200.0f);
    }

    // Full Beat/Tempo analysis strictly within the confines of an extracted GRAB sample bank!
    // Focuses on steady-state Bars 2, 3, and 4 (skipping Bar 1) whenever enough bars exist so a
    // mid-beat grab start or pickup fill never skews tempo detection!
    mpc::dsp::BeatAnalysisResult analyzeBpmFromBuffer(const SampleBank& bank, int grabBars) const
    {
        if (bank.interleaved.empty() || bank.sampleRate < 8000) return mpc::dsp::BeatAnalysisResult{};
        const size_t total = (size_t)bank.numFrames;
        const size_t minFrames = (size_t)bank.sampleRate * 4;
        if (grabBars >= 4 && total >= (size_t)bank.sampleRate * 6)
        {
            const size_t barFrames = total / (size_t)grabBars;
            const size_t startFrame = barFrames; // start at Bar 2!
            const size_t wantBars = (size_t)std::min(4, grabBars - 1); // Bars 2..5
            size_t span = std::min(total - startFrame, barFrames * wantBars);
            if (span >= minFrames)
            {
                return bts::analyzeBpmFromSamples(bank.interleaved.data() + startFrame * 2,
                                                  span, 0, 0, (double)bank.sampleRate);
            }
        }
        return bts::analyzeBpmFromSamples(bank.interleaved.data(), total, 0, 0, (double)bank.sampleRate);
    }

    // Live-edge BPM analysis helper for periodic background Auto-BPM while streaming
    mpc::dsp::BeatAnalysisResult analyzeBpmFromHistory()
    {
        const uint64_t totalWritten = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t avail = std::min<uint64_t>(totalWritten, (uint64_t)historyCapFrames_);
        if (avail == 0) return mpc::dsp::BeatAnalysisResult{};
        return analyzeBpmInHistoryRange(totalWritten - avail, totalWritten);
    }

    void sampleWorkerLoop()
    {
        uint32_t seenFlashSeq = flashSeq_.load(std::memory_order_acquire);
        bool toastWasActive = false;
        std::string lastNotifiedStatus;
        std::string lastNotifiedArtist;
        uint32_t lastTrackChangeSeq = btSink_.trackChangeSeq();
        int lastBtState = -1;
        int lastPhoneVolPct = -2;
        bool lastRecState = false;
        bool lastRecEnabled = true;
        int bpmTick = 0;
        int btMeterTick = 0;
        int tapeWaveTick = 0;
        int tapeCursorTick = 0;
        int sampleCursorTick = 0;
        int tapeWinTick = 0;
        int pracPocketTick = 0;
        int lastPracticeBeats = -1;
        int64_t nextPracticeLengthMs = 0;
        uint64_t lastTapeWaveWritten = 0;
        const int64_t workerStartMs = nowMs();

        int64_t nextDriveCheckMs = 0;
        while (!sampleWorkerStop_.load(std::memory_order_acquire))
        {
            const int64_t tNow = nowMs();
            const bool userQuiet = (tNow - lastUserTouchMs_.load(std::memory_order_relaxed)) >= 1800;
            if (sessionDisplayDirty_.load(std::memory_order_acquire) &&
                tNow >= sessionRefreshAt_.load(std::memory_order_acquire) &&
                sessionDisplayDirty_.exchange(false, std::memory_order_acq_rel))
                refreshSessionDisplays();

            // 0. Immediate Header OLED Toast + Session Info + BT Telemetry + REC/PAUSED/OFF History notifications
            const int transportToast = transportToast_.exchange(-1, std::memory_order_acq_rel);
            if (transportToast >= 0 && tNow - ctorMs_ > 400)
                flashStatus(transportToast == PulsePlay ? "PLAY / PAUSE" :
                            transportToast == PulseNext ? "NEXT TRACK" : "PREV TRACK", 1400);
            uint32_t fSeq = flashSeq_.load(std::memory_order_acquire);
            bool toastNow = (flashUntilMs_.load(std::memory_order_acquire) > tNow);
            const bool repaint = !sessionDisplayDirty_.load(std::memory_order_acquire);
            if (repaint && (fSeq != seenFlashSeq || toastNow != toastWasActive))
            {
                seenFlashSeq = fSeq;
                toastWasActive = toastNow;
                setNormalised(pToastActive_, toastNow ? 1.0f : 0.0f);
                notifyHostParameterChanged(pToastActive_);
                notifyHostParameterChanged(pHeaderInfo_);
                notifyHostParameterChanged(pPracHeader_);
            }
            else if (headerInfoDirty_.exchange(false, std::memory_order_acq_rel) && !toastNow)
            {
                notifyHostParameterChanged(pHeaderInfo_);
            }

            const bool exportDirty = exportInfoDirty_.exchange(false, std::memory_order_acq_rel);
            const bool confirming = getBool(pExportCfmShow_);
            if (!confirming && (exportDirty || !nextDriveCheckMs || (userQuiet && tNow >= nextDriveCheckMs)))
            {
                nextDriveCheckMs = tNow + 5000;
                const auto drv = bts::resolveExportDir(getInt(pExportDest_) == 0, getInt(pExportPath_), false).label();
                bool drvChanged = false;
                {
                    std::lock_guard<std::mutex> lk(kitMu_);
                    if (drv != cachedDriveLabel_) { cachedDriveLabel_ = drv; drvChanged = true; }
                }
                if (drvChanged) notifyHostParameterChanged(pExportDrive_);
            }
            // Long paths, including the plugin-folder fallback, exceed the 31-byte host display.
            if (confirming && userQuiet && nextExportPageMs_ && tNow >= nextExportPageMs_)
            {
                {
                    std::lock_guard<std::mutex> lk(kitMu_);
                    exportPathOffset_ += bts::exportDisplayPrefix(exportCfmPath_.substr(exportPathOffset_), 31).size();
                    if (exportPathOffset_ >= exportCfmPath_.size()) exportPathOffset_ = 0;
                }
                nextExportPageMs_ = tNow + 3000;
                notifyHostParameterChanged(pExportCfmPath_);
            }
            if (exportDirty)
            {
                notifyHostParameterChanged(pExportPreview_);
                notifyHostParameterChanged(pExportKitInfo_);
                notifyHostParameterChanged(pKitCountInfo_);
                notifyHostParameterChanged(pExportCfmWhat_);
                notifyHostParameterChanged(pExportCfmPath_);
            }

            if (repaint && padCellsDirty_.exchange(false, std::memory_order_acq_rel))
            {
                updatePadCellParams(true);
                notifyHostParameterChanged(pKitCountInfo_);
            }

            if (sliceInfoDirty_.exchange(false, std::memory_order_acq_rel))
            {
                notifyHostParameterChanged(pSliceInfo_);
            }

            // Reconcile true switches with BlueZ power loss, rejected pairing
            // and discovery expiry. Never turn either one on from the worker.
            if (btSink_.takePowerOffNotice() && getBool(pBtActive_))
            {
                set(pBtActive_, 0.0f);
                notifyHostParameterChanged(pBtActive_);
            }
            if (!sessionDisplayDirty_.load(std::memory_order_acquire) &&
                getBool(pPairMode_) && prevPairMode_.load() && !btSink_.pairRequested())
            {
                set(pPairMode_, 0.0f);
                notifyHostParameterChanged(pPairMode_);
            }
            std::string curStatus = btSink_.statusText();
            uint32_t curTrackSeq = btSink_.trackChangeSeq();
            if (curStatus != lastNotifiedStatus || curTrackSeq != lastTrackChangeSeq)
            {
                lastNotifiedStatus = curStatus;
                lastTrackChangeSeq = curTrackSeq;
                liveTempoTracker_.reset(); // New track / device switch -> allow instant fresh BPM lock
                notifyHostParameterChanged(pBtStatus_);
                notifyHostParameterChanged(pExportPreview_);
            }
            std::string curArtist = btSink_.trackArtist();
            if (curArtist != lastNotifiedArtist)
            {
                lastNotifiedArtist = curArtist;
                notifyHostParameterChanged(pBtArtist_);
            }
            int curBtState = btSink_.btState();
            if (repaint && curBtState != lastBtState)
            {
                lastBtState = curBtState;
                set(pBtState_, (float)curBtState);
                notifyHostParameterChanged(pBtState_);
            }
            int curPhonePct = btSink_.phoneVolumePercent();
            if (curPhonePct != lastPhoneVolPct)
            {
                lastPhoneVolPct = curPhonePct;
                notifyHostParameterChanged(pBtPhoneVol_);
            }
            bool recEnabled = getBool(pRecBuf_);
            bool recNow = recEnabled && isRecordingHistory_.load(std::memory_order_relaxed);
            if (repaint && (recNow != lastRecState || recEnabled != lastRecEnabled))
            {
                lastRecState = recNow;
                lastRecEnabled = recEnabled;
                setNormalised(pHistRecDot_, recNow ? 1.0f : 0.0f);
                notifyHostParameterChanged(pHistRecDot_);
                notifyHostParameterChanged(pHistInfo_);
            }

            // 0a. Timed behind-button pulse halos for all 1-tap action buttons (zero touch obstruction!)
            if (repaint && (tNow - workerStartMs) > 400)
            {
                for (int pid = 0; pid < kNumPulses; ++pid)
                {
                    bool wantLit = (pulseUntilMs_[(size_t)pid].load(std::memory_order_acquire) > tNow);
                    if (wantLit != pulseLit_[(size_t)pid])
                    {
                        pulseLit_[(size_t)pid] = wantLit;
                        setNormalised(pPulse_[pid], wantLit ? 1.0f : 0.0f);
                        notifyHostParameterChanged(pPulse_[pid]);
                    }
                }
            }

            // 0a2. Sparse BT stereo L/R input level meter (<= 4 Hz, strictly gated behind userQuiet!)
            if ((tNow - workerStartMs) > 400 && userQuiet && ++btMeterTick >= 13)
            {
                btMeterTick = 0;
                float mL = mpc::clamp(std::sqrt(btPeakL_.load(std::memory_order_relaxed)), 0.0f, 1.0f);
                float mR = mpc::clamp(std::sqrt(btPeakR_.load(std::memory_order_relaxed)), 0.0f, 1.0f);
                if (std::fabs(mL - getNormalised(pBtMeterL_)) >= 0.04f)
                {
                    setNormalised(pBtMeterL_, mL);
                    notifyHostParameterChanged(pBtMeterL_);
                }
                if (std::fabs(mR - getNormalised(pBtMeterR_)) >= 0.04f)
                {
                    setNormalised(pBtMeterR_, mR);
                    notifyHostParameterChanged(pBtMeterR_);
                }
            }

            // 0b. Publish the incoming clean snapshot and render off the audio thread.
            if (stagedBankPending_.load(std::memory_order_acquire))
            {
                bool needsRender = false;
                {
                    std::lock_guard<std::mutex> lk(stageMu_);
                    const int nextSl = 1 - activeSlice_.load(std::memory_order_acquire);
                    slices_[nextSl] = stagedSlices_;
                    activeSlice_.store(nextSl, std::memory_order_release);
                    needsRender = stagedHasAudio_ || cleanBank_.isUserCapture;
                    if (stagedHasAudio_)
                        cleanBank_ = std::move(stagedBank_);
                    else if (needsRender)
                        synthesizeDemoLoop(cleanBank_, sr_);
                    stagedBankPending_.store(false, std::memory_order_release);
                }
                if (needsRender)
                {
                    SampleBank rendered;
                    applyStemFocusToBank(cleanBank_, rendered);
                    int cur = activeBank_.load(std::memory_order_acquire);
                    int next = 1 - cur;
                    for (int wait = 0; wait < 10 && audioSafeBank_.load(std::memory_order_acquire) != cur; ++wait)
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    banks_[next] = std::move(rendered);
                    activeBank_.store(next, std::memory_order_release);
                    grabGeneration_.fetch_add(1, std::memory_order_release);
                }
                waveUpdatePending_.store(true, std::memory_order_release);
            }

            // 0c. Auto-pause phone over AVRCP when user hits a pad in Auto Monitor mode
            if (autoPausePending_.exchange(false, std::memory_order_acq_rel))
            {
                btSink_.triggerPause();
            }

            // 0d. Apply Tap Tempo or Live-Edge Auto/Project BPM sync after startup.
            float tapBpm = pendingTapBpm_.exchange(0.0f, std::memory_order_acq_rel);
            if (tapBpm >= 50.0f)
            {
                set(pBpmMode_, 2.0f); // Switch to Manual mode on tap
                set(pGrabBpm_, tapBpm);
                notifyHostParameterChanged(pBpmMode_);
                notifyHostParameterChanged(pGrabBpm_);
                char tmsg[32];
                std::snprintf(tmsg, sizeof(tmsg), "TAP: %.1f BPM", (double)tapBpm);
                flashStatus(tmsg, 1600);
            }
            else if ((tNow - workerStartMs) > 350 && ++bpmTick >= 320) // every ~6.4s when user is idle
            {
                bpmTick = 0;
                if (userQuiet)
                {
                    int mode = getInt(pBpmMode_);
                    if (mode == 1) // Project BPM
                    {
                        float pb = mpc::clamp((float)lastBpm_.load(std::memory_order_relaxed), 50.0f, 200.0f);
                        if (std::fabs(pb - get(pGrabBpm_)) >= 0.2f)
                        {
                            set(pGrabBpm_, pb);
                            notifyHostParameterChanged(pGrabBpm_);
                        }
                    }
                    else if (mode == 0 && recNow && getInt(pTapeZoom_) == 0 && get(pTapePos_) >= 0.992f) // Live-edge Auto-BPM ONLY at LIVE!
                    {
                        const auto ba = analyzeBpmFromHistory();
                        if (liveTempoTracker_.update(ba))
                        {
                            float est = mpc::clamp(liveTempoTracker_.bpm(), 50.0f, 200.0f);
                            if (est >= 50.0f && std::fabs(est - get(pGrabBpm_)) >= 0.4f)
                            {
                                set(pGrabBpm_, est);
                                notifyHostParameterChanged(pGrabBpm_);
                            }
                        }
                    }
                }
            }

            // 1a. Handle RAM Buffer PURGE (zeroes & releases physical RAM pages via madvise on Linux!)
            if (purgeReq_.take(tNow))
            {
                if ((tNow - workerStartMs) > 400)
                {
                    performPurgeHistory();
                    liveTempoTracker_.reset();
                    lastTapeWaveWritten = 0;
                }
            }

            // 1b. Handle Start New Kit reset button (clears active Add-Kit pad accumulator)
            if (newKitReq_.take(tNow))
            {
                if ((tNow - workerStartMs) > 400)
                {
                    {
                        std::lock_guard<std::mutex> lk(kitMu_);
                        if (activeKitPadCount_ > 0)
                            pushKitUndoLocked(mpc::clamp(getInt(pTargetPad_) - 1, 0, kMaxSlices - 1));
                        activeKitSlots_ = {};
                        activeKitName_.clear();
                        activeKitDir_.clear();
                        activeKitPadCount_ = 0;
                    }
                    syncingExportPad_.store(true, std::memory_order_release);
                    set(pTargetPad_, 1.0f);
                    set(pExportBank_, 0.0f);
                    set(pExportBankPad_, 0.0f);
                    notifyHostParameterChanged(pTargetPad_);
                    notifyHostParameterChanged(pExportBank_);
                    notifyHostParameterChanged(pExportBankPad_);
                    syncingExportPad_.store(false, std::memory_order_release);
                    updatePadCellParams(true);
                    notifyHostParameterChanged(pExportPreview_);
                    notifyHostParameterChanged(pExportKitInfo_);
                    notifyHostParameterChanged(pKitCountInfo_);
                    flashStatus("READY FOR NEW KIT (A01)", 2000);
                    triggerPulse(PulseNewKit, 550);
                }
            }

            // 1c. Handle UNDO PAD on EXPORT tab
            if (undoPadReq_.take(tNow))
            {
                if ((tNow - workerStartMs) > 400)
                    performUndoPad();
            }

            // 1d. Bi-directional Interactive 4x4 Pad Bank Map sync (EXPORT tab)
            if ((tNow - workerStartMs) > 400)
            {
                int bpadReq = exportBankPadReq_.exchange(-1, std::memory_order_acq_rel);
                int bankReq = exportBankReq_.exchange(-1, std::memory_order_acq_rel);
                int tgtReq  = targetPadSyncReq_.exchange(-1, std::memory_order_acq_rel);
                if (bpadReq >= 0)
                {
                    int bank = mpc::clamp(getInt(pExportBank_), 0, 3);
                    int newPad = mpc::clamp(bank * 16 + bpadReq, 0, kMaxSlices - 1);
                    syncingExportPad_.store(true, std::memory_order_release);
                    set(pTargetPad_, (float)(newPad + 1));
                    notifyHostParameterChanged(pTargetPad_);
                    syncingExportPad_.store(false, std::memory_order_release);
                    updatePadCellParams(true);
                    notifyHostParameterChanged(pExportKitInfo_);
                    notifyHostParameterChanged(pExportPreview_);
                }
                else if (bankReq >= 0)
                {
                    int relPad = mpc::clamp(getInt(pTargetPad_) - 1, 0, kMaxSlices - 1) % 16;
                    int newPad = mpc::clamp(bankReq * 16 + relPad, 0, kMaxSlices - 1);
                    syncingExportPad_.store(true, std::memory_order_release);
                    set(pTargetPad_, (float)(newPad + 1));
                    set(pExportBankPad_, (float)relPad);
                    notifyHostParameterChanged(pTargetPad_);
                    notifyHostParameterChanged(pExportBankPad_);
                    syncingExportPad_.store(false, std::memory_order_release);
                    updatePadCellParams(true);
                    notifyHostParameterChanged(pExportKitInfo_);
                }
                else if (tgtReq >= 0)
                {
                    int bank = tgtReq / 16;
                    int relPad = tgtReq % 16;
                    syncingExportPad_.store(true, std::memory_order_release);
                    if (getInt(pExportBank_) != bank)
                    {
                        set(pExportBank_, (float)bank);
                        notifyHostParameterChanged(pExportBank_);
                    }
                    if (getInt(pExportBankPad_) != relPad)
                    {
                        set(pExportBankPad_, (float)relPad);
                        notifyHostParameterChanged(pExportBankPad_);
                    }
                    syncingExportPad_.store(false, std::memory_order_release);
                    updatePadCellParams(true);
                }
            }

            // 1e. Handle CAPTURE Timeline Zoom (Full / 1M / 15S) cleanly without losing current grab anchor!
            if (tapeZoomReq_.take(tNow))
            {
                applyTapeZoomChange(true);
            }

            // 1. Handle Jump Live (snap Tape Pos back to LIVE edge immediately)
            if (jumpLiveReq_.take(tNow))
            {
                uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
                uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
                int zm = getInt(pTapeZoom_);
                if (av >= 4410 && zm > 0)
                {
                    uint64_t vS = 0, vE = 0;
                    bts::computeZoomedTapeView(tw, av, tw, zm, sr_, vS, vE);
                    tapeViewStartAbs_.store(vS, std::memory_order_release);
                    tapeViewEndAbs_.store(vE, std::memory_order_release);
                }
                else
                {
                    tapeViewStartAbs_.store(0, std::memory_order_release);
                    tapeViewEndAbs_.store(0, std::memory_order_release);
                }
                syncingTapePos_.store(true, std::memory_order_release);
                set(pTapePos_, 1.0f);
                notifyHostParameterChanged(pTapePos_);
                syncingTapePos_.store(false, std::memory_order_release);
                // Turn off LOOP AUDITION, clear pad mute hold, and resume phone BT playback!
                if (getBool(pTapePlay_))
                {
                    set(pTapePlay_, 0.0f);
                    notifyHostParameterChanged(pTapePlay_);
                }
                clearPadMuteHold_.store(true, std::memory_order_release);
                btSink_.triggerPlay();
                tapeAudRestart_.store(true, std::memory_order_release);
                updateTapeWaveformMeters(tw, true);
                updateTapeGrabStartParam(true);
                flashStatus(btSink_.isConnected() ? "LIVE · RESUMED BT" : "JUMPED TO LIVE", 1600);
            }

            // 2. Handle Grab Now (snapshot from rolling history)
            if (grabReq_.take(tNow))
            {
                performGrabFromHistory();
            }

            // 3. Handle FLIP (jump linearly to a new Grab area in the tape!) and Re-Slice
            if (flipReq_.take(tNow))
            {
                performFlipGrab(tNow);
            }

            if (resliceReq_.take(tNow))
            {
                int bIdx = activeBank_.load(std::memory_order_acquire);
                recomputeSlicesIntoInactive(bIdx, getInt(pSliceMode_), getInt(pSlices_), get(pSense_), false);
                updateChopMarkerParams(true);
                loadSliceIntoEditParams(mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1), true);
            }

            // 4. Debounce export and ignore button echoes during initial host setup.
            if (exportArmed_.load(std::memory_order_acquire) && (tNow - workerStartMs) > 400)
            {
                int64_t since = exportOnSinceMs_.load(std::memory_order_acquire);
                if (since > 0 && tNow - since >= 120)
                {
                    if (exportArmed_.exchange(false, std::memory_order_acq_rel))
                        performExportKit();
                }
            }

            // 4b. Refresh waveform meters if a project state load swapped a sample
            if (userQuiet && waveUpdatePending_.exchange(false, std::memory_order_acq_rel))
            {
                int bIdx = activeBank_.load(std::memory_order_acquire);
                loadSliceIntoEditParams(mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1), true);
                updateWaveformMeters(banks_[bIdx], true);
                updateChopMarkerParams(true);
            }

            // 5. Sync SLICE page parameters when user taps a pad, turns Slice #, toggles ALL/ZOOM, or drags zoom markers
            int padSel = padSelectedSlice_.exchange(-1, std::memory_order_acq_rel);
            int knobSel = editSliceReq_.exchange(-1, std::memory_order_acq_rel);
            if ((tNow - workerStartMs) > 400)
            {
                if (padSel >= 0)
                {
                    loadSliceIntoEditParams(padSel, true);
                    exportInfoDirty_.store(true, std::memory_order_release);
                }
                else if (knobSel >= 0)
                {
                    loadSliceIntoEditParams(knobSel, true);
                    exportInfoDirty_.store(true, std::memory_order_release);
                }
                else if (gridShiftSyncReq_.take(tNow))
                {
                    updateChopMarkerParams(true);
                    loadSliceIntoEditParams(mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1), true);
                }

                if (sliceZoomDirty_.exchange(false, std::memory_order_acq_rel))
                {
                    int bIdx = activeBank_.load(std::memory_order_acquire);
                    loadSliceIntoEditParams(mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1), true);
                    updateWaveformMeters(banks_[bIdx], true);
                }

                if (zoomEditSyncDirty_.exchange(false, std::memory_order_acq_rel))
                {
                    const int bIdx = activeBank_.load(std::memory_order_acquire);
                    const SampleBank& bank = banks_[bIdx];
                    const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
                    int sIdx = mpc::clamp(getInt(pEditSlice_) - 1, 0, std::max(0, st.count - 1));
                    uint32_t sF = 0, eF = 0;
                    resolveSliceBounds(sIdx, bank, st, mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f),
                                       mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f), sF, eF);
                    float denom = bank.numFrames > 2 ? (float)(bank.numFrames - 2) : 1.0f;
                    syncingSliceParams_.store(true, std::memory_order_release);
                    set(pSlStart_, mpc::clamp((float)sF / denom, 0.0f, 0.995f));
                    set(pSlEnd_,   mpc::clamp((float)eF / denom, 0.005f, 1.0f));
                    syncingSliceParams_.store(false, std::memory_order_release);
                    notifyHostParameterChanged(pSlStart_);
                    notifyHostParameterChanged(pSlEnd_);
                    notifyHostParameterChanged(pSliceInfo_);
                }

                // 5b. Sync passive chop boundary lines after Start/End edits (debounced 180 ms so knob drags stay silky)
                if (chopMarkersDirty_.load(std::memory_order_acquire)
                    && (tNow - lastUserTouchMs_.load(std::memory_order_relaxed)) >= 180)
                {
                    if (chopMarkersDirty_.exchange(false, std::memory_order_acq_rel))
                    {
                        updateChopMarkerParams(true);
                        // Also keep Zoom Start/End sliders synced if user turned the START/END Q-Link knobs!
                        if (getInt(pSliceZoom_) == 1)
                        {
                            const int bIdx = activeBank_.load(std::memory_order_acquire);
                            const SampleBank& bank = banks_[bIdx];
                            const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
                            int sIdx = mpc::clamp(getInt(pEditSlice_) - 1, 0, std::max(0, st.count - 1));
                            uint32_t sF = 0, eF = 0;
                            resolveSliceBounds(sIdx, bank, st, mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f),
                                               mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f), sF, eF);
                            const uint32_t zS = sliceZoomStartFrame_.load(std::memory_order_acquire);
                            const uint32_t zE = sliceZoomEndFrame_.load(std::memory_order_acquire);
                            if (zE > zS + 2)
                            {
                                float zDen = (float)(zE - zS);
                                syncingSliceParams_.store(true, std::memory_order_release);
                                set(pZoomSlStart_, mpc::clamp((float)(sF > zS ? (sF - zS) : 0u) / zDen, 0.0f, 0.99f));
                                set(pZoomSlEnd_,   mpc::clamp((float)(eF > zS ? (eF - zS) : 1u) / zDen, 0.01f, 1.0f));
                                syncingSliceParams_.store(false, std::memory_order_release);
                                notifyHostParameterChanged(pZoomSlStart_);
                                notifyHostParameterChanged(pZoomSlEnd_);
                            }
                        }
                    }
                }

                // 5c. Sync CAPTURE amber Grab Window live (no quiet-window stall!) so dragging Tape Pos moves a locked N-bar box!
                if (tapeGrabStartDirty_.load(std::memory_order_acquire) && ++tapeWinTick >= 2)
                {
                    tapeWinTick = 0;
                    if (tapeGrabStartDirty_.exchange(false, std::memory_order_acq_rel))
                        updateTapeGrabStartParam(true);
                }

                // 6. Normalize active sample bank to -0.5 dBFS on user tap
                if (normalizeReq_.take(tNow))
                {
                    performNormalize();
                }

                // 7. Sparse, delta-only refresh of 64-bar Tape waveform + RAM fill bar (every ~3s, idle only)
                if (userQuiet && ++tapeWaveTick >= 150)
                {
                    tapeWaveTick = 0;
                    uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
                    if (tw >= 4410 && (tw - lastTapeWaveWritten) >= 22050)
                    {
                        lastTapeWaveWritten = tw;
                        uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
                        float fill = historyCapFrames_ > 0 ? mpc::clamp((float)av / (float)historyCapFrames_, 0.0f, 1.0f) : 0.0f;
                        if (std::fabs(fill - getNormalised(pHistFill_)) >= 0.01f)
                        {
                            setNormalised(pHistFill_, fill);
                            notifyHostParameterChanged(pHistFill_);
                        }
                        updateTapeWaveformMeters(tw, true);
                        updateTapeGrabStartParam(true);
                        notifyHostParameterChanged(pHistInfo_);
                    }
                }

                // 8. Keep periodic cursor updates out of touch gestures.
                //    NEVER mutates pTapePos_ so the highlighted Grab Window stays 100% locked in place!
                const int playing = playingControl_.load(std::memory_order_acquire);
                const bool pracActiveNow = playing == pPracLoop_;
                if (userQuiet && (playing == pTapePlay_ || pracActiveNow) && ++tapeCursorTick >= 100)
                {
                    tapeCursorTick = 0;
                    uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
                    if (tw >= 4410)
                    {
                        float cur = tapeAudCursorNorm_.load(std::memory_order_relaxed);
                        if (std::fabs(cur - getNormalised(pTapeAudCursor_)) >= 0.004f)
                        {
                            setNormalised(pTapeAudCursor_, cur);
                            notifyHostParameterChanged(pTapeAudCursor_);
                        }
                    }
                }

                if (userQuiet && playing == pSamplePlay_ && ++sampleCursorTick >= 100)
                {
                    sampleCursorTick = 0;
                    float scur = sampleCursorNorm_.load(std::memory_order_relaxed);
                    if (std::fabs(scur - getNormalised(pSampleCursor_)) >= 0.004f)
                    {
                        setNormalised(pSampleCursor_, scur);
                        notifyHostParameterChanged(pSampleCursor_);
                    }
                }

                // 9. Practice Studio worker tasks: MIDI Remote, Bookmarks A-D, Beat-1 Practice Loop Alignment,
                //    Stem Focus bank render, Step-Up sync, knob resets and loop display.
                uint32_t rstMask = knobResetMask_.exchange(0, std::memory_order_acq_rel);
                if (rstMask != 0)
                    processKnobResets(rstMask);

                uint32_t smplRstMask = sampleResetMask_.exchange(0, std::memory_order_acq_rel);
                if (smplRstMask != 0)
                    processSampleKnobResets(smplRstMask);

                processChoiceSteps();

                if (pracExportLoopReq_.exchange(false, std::memory_order_acq_rel))
                    performExportPracticeLoop();

                int nudgeBars = pracNudgeReq_.exchange(0, std::memory_order_acq_rel);
                if (nudgeBars != 0)
                    nudgePracticeLoopByBars(nudgeBars);

                int panDir = tapeViewPanReq_.exchange(0, std::memory_order_acq_rel);
                if (panDir != 0)
                    panZoomedTapeView(panDir);

                if (stopTapePlayNotifyReq_.exchange(false, std::memory_order_acq_rel))
                    notifyHostParameterChanged(pTapePlay_);

                if (stopPracLoopNotifyReq_.exchange(false, std::memory_order_acq_rel))
                    notifyHostParameterChanged(pPracLoop_);

                if (stopSamplePlayNotifyReq_.exchange(false, std::memory_order_acq_rel))
                    notifyHostParameterChanged(pSamplePlay_);

                if (pracPlayEnsureReq_.exchange(false, std::memory_order_acq_rel))
                {
                    if (getBool(pTapePlay_))
                    {
                        set(pTapePlay_, 0.0f);
                        notifyHostParameterChanged(pTapePlay_);
                    }
                    if (!getBool(pPracLoop_))
                    {
                        syncingPracParams_.store(true, std::memory_order_release);
                        set(pPracLoop_, 1.0f);
                        notifyHostParameterChanged(pPracLoop_);
                        syncingPracParams_.store(false, std::memory_order_release);
                    }
                    flashStatus("RESTART FROM BEAT 1", 1200);
                }

                if (pracStepRunReq_.exchange(false, std::memory_order_acq_rel))
                {
                    if (getBool(pTapePlay_))
                    {
                        set(pTapePlay_, 0.0f);
                        notifyHostParameterChanged(pTapePlay_);
                    }
                    pracRestartReq_.store(true, std::memory_order_release);
                    if (!getBool(pPracLoop_))
                    {
                        syncingPracParams_.store(true, std::memory_order_release);
                        set(pPracLoop_, 1.0f);
                        notifyHostParameterChanged(pPracLoop_);
                        syncingPracParams_.store(false, std::memory_order_release);
                    }
                    pracInfoDirty_.store(true, std::memory_order_release);
                    flashStatus("STEP-UP RESTART", 1300);
                }

                int rcmdInt = pracRemoteCmd_.exchange(0, std::memory_order_acq_rel);
                if (rcmdInt > 0)
                    handlePracticeRemoteCommand((mpc::dsp::PracticeRemoteCmd)rcmdInt);

                // Smooth live wing repaint while dragging center window pan (~15 Hz, zero host flood!)
                if (pracPanUiDirty_.exchange(false, std::memory_order_acq_rel))
                {
                    syncingPracWings_.store(true, std::memory_order_release);
                    notifyHostParameterChanged(pPracLoopStart_);
                    notifyHostParameterChanged(pPracLoopEnd_);
                    syncingPracWings_.store(false, std::memory_order_release);
                }

                // Beat-Snapped Practice Loop Wing / Window-Pan drag release (debounced 160 ms after finger lifts!)
                if (pracWingSnapReq_.load(std::memory_order_acquire)
                    && (tNow - lastUserTouchMs_.load(std::memory_order_relaxed)) >= 160)
                {
                    if (pracWingSnapReq_.exchange(false, std::memory_order_acq_rel))
                        snapPracticeWingsToBeats();
                }

                // Beat-1 Downbeat Alignment for Practice Loop Click & Gap-Drop (debounced 180 ms after drag!)
                if (pracAlignReq_.load(std::memory_order_acquire)
                    && (tNow - lastUserTouchMs_.load(std::memory_order_relaxed)) >= 180)
                {
                    if (pracAlignReq_.exchange(false, std::memory_order_acq_rel))
                        alignPracticeLoopToBeat1();
                }

                // Non-destructive Stem-Focus render onto active SLICE/EXPORT sample bank (0 ms pad latency!)
                if (stemBankDirty_.load(std::memory_order_acquire)
                    && (tNow - lastUserTouchMs_.load(std::memory_order_relaxed)) >= 180)
                {
                    if (stemBankDirty_.exchange(false, std::memory_order_acq_rel))
                        rerenderActiveBankWithStemFocus();
                }

                int bmTap = pracBmTapReq_.exchange(-1, std::memory_order_acq_rel);
                if (bmTap >= 0)
                    handlePracticeBookmarkTap(bmTap);

                if (pracBmConsumePending_.exchange(false, std::memory_order_acq_rel))
                {
                    int jumped = -1;
                    mpc::dsp::PracticeBookmark bmCopy{};
                    {
                        std::lock_guard<std::mutex> lk(pracMu_);
                        jumped = bmBank_.consumeQueuedJump();
                        if (jumped >= 0) bmCopy = bmBank_.slot(jumped);
                    }
                    if (jumped >= 0 && bmCopy.valid)
                    {
                        pracBmLoopStart_.store(bmCopy.startAbs, std::memory_order_release);
                        pracBmLoopEnd_.store(bmCopy.endAbs, std::memory_order_release);
                        ensureRangeVisibleInZoomedView(bmCopy.startAbs, bmCopy.endAbs);
                        syncPracWingParamsFromAbs(bmCopy.startAbs, bmCopy.endAbs, true);
                        updateBookmarkStateParams(true);
                        pracAlignedBpm_.store(bmCopy.bpm, std::memory_order_relaxed);
                        pracInfoDirty_.store(true, std::memory_order_release);
                    }
                }

                float stepSpd = pracStepSpeedSyncReq_.exchange(-1.0f, std::memory_order_acq_rel);
                if (stepSpd >= 50.0f)
                {
                    syncingPracParams_.store(true, std::memory_order_release);
                    set(pPracSpeed_, stepSpd);
                    notifyHostParameterChanged(pPracSpeed_);
                    syncingPracParams_.store(false, std::memory_order_release);
                    char smsg[32];
                    std::snprintf(smsg, sizeof(smsg), "STEP UP -> %d%%", (int)std::lround(stepSpd));
                    flashStatus(smsg, 1400);
                    pracInfoDirty_.store(true, std::memory_order_release);
                }

                if (pracStepInfoDirty_.exchange(false, std::memory_order_acq_rel))
                {
                    notifyHostParameterChanged(pPracStepInfo_);
                    notifyHostParameterChanged(pPracHeader_);
                }

                const bool practiceChanged = pracInfoDirty_.exchange(false, std::memory_order_acq_rel);
                if (practiceChanged)
                {
                    notifyHostParameterChanged(pPracHeader_);
                    notifyHostParameterChanged(pPracStepInfo_);
                }
                // Keep the length visible during drags and while the buffer fills.
                // Only repaint on a change of musical length, never on every frame.
                if (practiceChanged || tNow >= nextPracticeLengthMs)
                {
                    nextPracticeLengthMs = tNow + 100;
                    const int beats = practiceBeatCount();
                    if (beats != lastPracticeBeats)
                    {
                        lastPracticeBeats = beats;
                        notifyHostParameterChanged(pPracLength_);
                    }
                }

                if (pracPocketDirty_.load(std::memory_order_acquire) && ++pracPocketTick >= 12)
                {
                    pracPocketTick = 0;
                    if (pracPocketDirty_.exchange(false, std::memory_order_acq_rel))
                    {
                        float pos = padPocket_.normalizedMeterPos();
                        setNormalised(pPracPocketPos_, pos);
                        notifyHostParameterChanged(pPracPocketPos_);
                        notifyHostParameterChanged(pPracPocketTxt_);
                    }
                }

            }

            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    // Single source of truth for exact [startAbs, endAbs] captured by GRAB and looped by AUDITION,
    // plus the active visible [viewStartAbs, viewEndAbs] for Full / 1M / 15S tape zoom!
    // Pure integer/double math (safe to call from BOTH process() and worker thread!).
    void resolveTapeViewAndGrab(uint64_t totalWritten, uint64_t avail,
                                uint64_t& outStartAbs, uint64_t& outEndAbs,
                                uint64_t& outViewStartAbs, uint64_t& outViewEndAbs) const
    {
        const uint64_t oldestAbs = totalWritten - avail;
        static const int kBarCounts[5] = { 1, 2, 4, 8, 16 };
        const int bars = kBarCounts[mpc::clamp(getInt(pGrabBars_), 0, 4)];
        const double bpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
        const float tp = mpc::clamp(get(pTapePos_), 0.0f, 1.0f);
        const int zoom = getInt(pTapeZoom_);

        if (zoom <= 0)
        {
            outViewStartAbs = oldestAbs;
            outViewEndAbs = totalWritten;
            bts::computeStartAnchoredGrabBounds(totalWritten, avail, tp, bars, bpm, sr_, kMaxGrabSeconds,
                                                outStartAbs, outEndAbs);
            return;
        }

        uint64_t vS = tapeViewStartAbs_.load(std::memory_order_acquire);
        uint64_t vE = tapeViewEndAbs_.load(std::memory_order_acquire);
        if (vE <= vS + 64 || vS < oldestAbs || vE > totalWritten)
        {
            uint64_t fallbackAnchor = oldestAbs + (uint64_t)std::llround((double)tp * (double)avail);
            bts::computeZoomedTapeView(totalWritten, avail, fallbackAnchor, zoom, sr_, vS, vE);
        }
        outViewStartAbs = vS;
        outViewEndAbs = vE;

        const double wantSec = std::min<double>((double)kMaxGrabSeconds, (double)bars * 4.0 * (60.0 / bpm));
        const uint64_t maxFrames = (uint64_t)kMaxGrabSeconds * (uint64_t)std::llround(sr_);
        uint64_t grabFrames = std::min<uint64_t>((uint64_t)std::llround(wantSec * sr_), maxFrames);
        if (grabFrames > avail) grabFrames = avail;

        if (vE >= totalWritten && tp >= 0.992f)
        {
            outEndAbs = totalWritten;
            outStartAbs = (totalWritten > oldestAbs + grabFrames) ? (totalWritten - grabFrames) : oldestAbs;
            return;
        }
        const uint64_t vSpan = vE - vS;
        uint64_t startAbs = vS + (uint64_t)std::llround((double)tp * (double)vSpan);
        uint64_t endAbs = startAbs + grabFrames;
        if (endAbs > totalWritten)
        {
            endAbs = totalWritten;
            startAbs = (endAbs > oldestAbs + grabFrames) ? (endAbs - grabFrames) : oldestAbs;
        }
        outStartAbs = startAbs;
        outEndAbs = endAbs;
    }

    double resolveActivePracticeLoop(uint64_t totalWritten, uint64_t avail,
                                   uint64_t& outPracS, uint64_t& outPracE,
                                   uint64_t& outVS, uint64_t& outVE) const
    {
        resolveTapeViewAndGrab(totalWritten, avail, outPracS, outPracE, outVS, outVE);
        return selectPracticeRange(totalWritten, avail, outPracS, outPracE);
    }

    // The grab is the fallback. Only a valid bookmark or adjusted loop can
    // override its tempo, and never in Project or Manual mode.
    double selectPracticeRange(uint64_t totalWritten, uint64_t avail,
                               uint64_t& outPracS, uint64_t& outPracE) const
    {
        const double grabBpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
        const uint64_t oldestAbs = totalWritten - avail;
        const uint64_t bmS = pracBmLoopStart_.load(std::memory_order_acquire);
        const uint64_t bmE = pracBmLoopEnd_.load(std::memory_order_acquire);
        const uint64_t alS = pracAlignedStart_.load(std::memory_order_acquire);
        const uint64_t alE = pracAlignedEnd_.load(std::memory_order_acquire);
        if (bmE > bmS + 2048 && bmS >= oldestAbs && bmE <= totalWritten)
        {
            outPracS = bmS;
            outPracE = bmE;
        }
        else if (alE > alS + 2048 && alS >= oldestAbs && alE <= totalWritten)
        {
            outPracS = alS;
            outPracE = alE;
        }
        else return grabBpm;
        const double bpm = pracAlignedBpm_.load(std::memory_order_relaxed);
        return getInt(pBpmMode_) == 0 && bpm >= 50.0 && bpm <= 200.0 ? bpm : grabBpm;
    }

    // Re-anchors the visible tape view when user toggles Full / 1M / 15S while keeping the active Practice/Grab loop centered!
    void applyTapeZoomChange(bool notifyHost)
    {
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        const int zoom = getInt(pTapeZoom_);
        if (av < 4410)
        {
            tapeViewStartAbs_.store(0, std::memory_order_release);
            tapeViewEndAbs_.store(0, std::memory_order_release);
            updateTapeGrabStartParam(notifyHost);
            return;
        }

        // Resolve the EXACT currently active Practice Loop (Bookmark -> Winged/Aligned -> Grab) BEFORE switching zoom!
        const uint64_t oldestAbs = tw - av;
        uint64_t activePracS = 0, activePracE = 0, prevVS = oldestAbs, prevVE = tw;
        resolveActivePracticeLoop(tw, av, activePracS, activePracE, prevVS, prevVE);
        const float curTp = mpc::clamp(get(pTapePos_), 0.0f, 1.0f);
        const bool wasLive = (prevVE >= tw && curTp >= 0.992f);

        const uint64_t bmE = pracBmLoopEnd_.load(std::memory_order_acquire);
        const uint64_t alE = pracAlignedEnd_.load(std::memory_order_acquire);
        const bool hasExplicitPrac = (bmE > 0 || alE > 0) && (activePracE > activePracS + 2048);

        uint64_t anchorAbs = hasExplicitPrac
            ? activePracS
            : (wasLive ? tw : (prevVS + (uint64_t)std::llround((double)curTp * (double)(prevVE - prevVS))));

        uint64_t newVS = oldestAbs, newVE = tw;
        if (zoom > 0)
            bts::computeZoomedTapeView(tw, av, anchorAbs, zoom, sr_, newVS, newVE);
        tapeViewStartAbs_.store(newVS, std::memory_order_release);
        tapeViewEndAbs_.store(newVE, std::memory_order_release);

        float newTp = 1.0f;
        if (!wasLive && newVE > newVS)
            newTp = mpc::clamp((float)((double)(anchorAbs > newVS ? (anchorAbs - newVS) : 0u) / (double)(newVE - newVS)), 0.0f, 0.99f);

        syncingTapePos_.store(true, std::memory_order_release);
        set(pTapePos_, newTp);
        if (notifyHost) notifyHostParameterChanged(pTapePos_);
        syncingTapePos_.store(false, std::memory_order_release);

        updateTapeWaveformMeters(tw, notifyHost);
        updateTapeGrabStartParam(notifyHost);
        // Force-sync Practice wings & amber highlight to the exact new zoomed [newVS..newVE] coordinate space!
        if (activePracE > activePracS + 2048)
            syncPracWingParamsFromAbs(activePracS, activePracE, notifyHost, /*forceNotify=*/true);

        static const char* kZoomNames[3] = { "FULL BUFFER", "1M ZOOM", "15S ZOOM" };
        char msg[32];
        std::snprintf(msg, sizeof(msg), "VIEW: %s", kZoomNames[mpc::clamp(zoom, 0, 2)]);
        if (notifyHost) flashStatus(msg, 1200);
    }

    // Smoothly pans the zoomed 1M / 15S waveform viewport left or right by 50% of its visible span.
    // If currently in full view, zooms straight into 1M so the arrow always responds usefully!
    void panZoomedTapeView(int dir)
    {
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < 4410 || dir == 0) return;
        const uint64_t oldestAbs = tw - av;

        int zoom = getInt(pTapeZoom_);
        if (zoom <= 0)
        {
            set(pTapeZoom_, 1.0f); // switch to 1M zoom first!
            notifyHostParameterChanged(pTapeZoom_);
            applyTapeZoomChange(true);
            return;
        }

        uint64_t vS = tapeViewStartAbs_.load(std::memory_order_acquire);
        uint64_t vE = tapeViewEndAbs_.load(std::memory_order_acquire);
        if (vE <= vS + 64 || vS < oldestAbs || vE > tw)
            bts::computeZoomedTapeView(tw, av, tw, zoom, sr_, vS, vE);

        const uint64_t span = vE - vS;
        if (span >= av)
        {
            flashStatus("BUFFER FITS IN VIEW", 1100);
            return;
        }
        const int64_t step = (int64_t)dir * (int64_t)std::max<uint64_t>(1, span / 2);
        int64_t newVS = (int64_t)vS + step;
        if (newVS < (int64_t)oldestAbs) newVS = (int64_t)oldestAbs;
        if (newVS + (int64_t)span > (int64_t)tw)
            newVS = std::max<int64_t>((int64_t)oldestAbs, (int64_t)tw - (int64_t)span);
        const uint64_t uVS = (uint64_t)newVS;
        const uint64_t uVE = std::min<uint64_t>(tw, uVS + span);

        tapeViewStartAbs_.store(uVS, std::memory_order_release);
        tapeViewEndAbs_.store(uVE, std::memory_order_release);
        updateTapeWaveformMeters(tw, true);
        updateTapeGrabStartParam(true);

        const uint64_t bmS = pracBmLoopStart_.load(std::memory_order_acquire);
        const uint64_t bmE = pracBmLoopEnd_.load(std::memory_order_acquire);
        const uint64_t alS = pracAlignedStart_.load(std::memory_order_acquire);
        const uint64_t alE = pracAlignedEnd_.load(std::memory_order_acquire);
        if (bmE > bmS + 2048 && bmS >= oldestAbs && bmE <= tw)
            syncPracWingParamsFromAbs(bmS, bmE, true);
        else if (alE > alS + 2048 && alS >= oldestAbs && alE <= tw)
            syncPracWingParamsFromAbs(alS, alE, true);

        const double offSec = (double)(tw > uVE ? (tw - uVE) : 0u) / std::max(1.0, sr_);
        char msg[32];
        if (offSec < 0.5)
            std::snprintf(msg, sizeof(msg), "VIEW: LIVE EDGE");
        else
            std::snprintf(msg, sizeof(msg), "VIEW: -%.0fs FROM LIVE", offSec);
        flashStatus(msg, 1100);
    }

    // Auto-centers the zoomed 1M / 15S waveform view whenever a loop nudge or Bookmark jump leaves the screen!
    void ensureRangeVisibleInZoomedView(uint64_t startAbs, uint64_t endAbs)
    {
        const int zoom = getInt(pTapeZoom_);
        if (zoom <= 0 || endAbs <= startAbs) return;
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < 4410) return;
        const uint64_t oldestAbs = tw - av;
        uint64_t vS = tapeViewStartAbs_.load(std::memory_order_acquire);
        uint64_t vE = tapeViewEndAbs_.load(std::memory_order_acquire);
        if (vE <= vS + 64 || vS < oldestAbs || vE > tw) return;

        const uint64_t margin = (vE - vS) / 16;
        if (startAbs < vS + margin || endAbs + margin > vE)
        {
            uint64_t newVS = oldestAbs, newVE = tw;
            bts::computeZoomedTapeView(tw, av, startAbs, zoom, sr_, newVS, newVE);
            tapeViewStartAbs_.store(newVS, std::memory_order_release);
            tapeViewEndAbs_.store(newVE, std::memory_order_release);
            updateTapeWaveformMeters(tw, true);
            updateTapeGrabStartParam(true);
        }
    }

    void computeGrabBounds(uint64_t totalWritten, uint64_t avail, float tapePos, int bars, double bpm,
                           uint64_t& outStartAbs, uint64_t& outEndAbs) const
    {
        bts::computeStartAnchoredGrabBounds(totalWritten, avail, tapePos, bars, bpm, sr_, kMaxGrabSeconds,
                                            outStartAbs, outEndAbs);
    }

    void updateTapeGrabStartParam(bool notifyHost)
    {
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t avail = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        const float tp = mpc::clamp(get(pTapePos_), 0.0f, 1.0f);
        static const int kBarCounts[5] = { 1, 2, 4, 8, 16 };
        const int bars = kBarCounts[mpc::clamp(getInt(pGrabBars_), 0, 4)];
        const double bpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);

        float startN = 0.0f;
        float endN = tp;
        if (avail >= 4410)
        {
            uint64_t sAbs = 0, eAbs = 0, vS = 0, vE = 0;
            resolveTapeViewAndGrab(tw, avail, sAbs, eAbs, vS, vE);
            const double vSpan = (double)std::max<uint64_t>(1, vE - vS);
            startN = mpc::clamp((float)((double)(sAbs > vS ? (sAbs - vS) : 0u) / vSpan), 0.0f, 0.99f);
            endN   = mpc::clamp((float)((double)(eAbs > vS ? (eAbs - vS) : 1u) / vSpan), startN + 0.01f, 1.0f);
        }
        else
        {
            // Preview proportional forward window on empty baseline before first BT stream arrives
            const int zoom = getInt(pTapeZoom_);
            const double baseSec = (zoom == 2) ? 15.0 : 60.0;
            const double wantSec = std::min<double>((double)kMaxGrabSeconds, (double)bars * 4.0 * (60.0 / bpm));
            const float winFrac = mpc::clamp((float)(wantSec / baseSec), 0.04f, 1.0f);
            if (tp >= 0.992f)
            {
                endN = 1.0f;
                startN = std::max(0.0f, 1.0f - winFrac);
            }
            else
            {
                startN = std::min(tp, std::max(0.0f, 1.0f - winFrac));
                endN = std::min(1.0f, startN + winFrac);
            }
        }

        syncingTapeWindow_.store(true, std::memory_order_release);
        if (!notifyHost || std::fabs(startN - getNormalised(pTapeGrabStart_)) >= 0.002f)
        {
            setNormalised(pTapeGrabStart_, startN);
            if (notifyHost) notifyHostParameterChanged(pTapeGrabStart_);
        }
        if (!notifyHost || std::fabs(endN - getNormalised(pTapeGrabEnd_)) >= 0.002f)
        {
            setNormalised(pTapeGrabEnd_, endN);
            if (notifyHost) notifyHostParameterChanged(pTapeGrabEnd_);
        }
        syncingTapeWindow_.store(false, std::memory_order_release);
        // ALWAYS keep Practice wings & amber highlight 1:1 locked to the exact playing Practice loop in the active view!
        if (avail >= 4410)
        {
            uint64_t pracS = 0, pracE = 0, pVS = 0, pVE = 0;
            resolveActivePracticeLoop(tw, avail, pracS, pracE, pVS, pVE);
            if (pracE > pracS + 64)
                syncPracWingParamsFromAbs(pracS, pracE, notifyHost);
        }
        else
        {
            syncingPracWings_.store(true, std::memory_order_release);
            if (!notifyHost || std::fabs(startN - getNormalised(pPracLoopStart_)) >= 0.002f)
            {
                setNormalised(pPracLoopStart_, startN);
                if (notifyHost) notifyHostParameterChanged(pPracLoopStart_);
            }
            if (!notifyHost || std::fabs(endN - getNormalised(pPracLoopEnd_)) >= 0.002f)
            {
                setNormalised(pPracLoopEnd_, endN);
                if (notifyHost) notifyHostParameterChanged(pPracLoopEnd_);
            }
            const float panN = mpc::clamp(0.5f * (startN + endN), 0.0f, 1.0f);
            if (!notifyHost || std::fabs(panN - getNormalised(pPracLoopPan_)) >= 0.002f)
            {
                setNormalised(pPracLoopPan_, panN);
                if (notifyHost) notifyHostParameterChanged(pPracLoopPan_);
            }
            syncingPracWings_.store(false, std::memory_order_release);
        }
        if (notifyHost) notifyHostParameterChanged(pTapeWinInfo_);
    }

    void updateTapeWaveformMeters(uint64_t totalWritten, bool notifyHost)
    {
        uint64_t avail = std::min<uint64_t>(totalWritten, (uint64_t)historyCapFrames_);
        if (avail < (uint64_t)kTapeBars || historyBuf_.empty())
            return;

        uint64_t sAbs = 0, eAbs = 0, vS = 0, vE = 0;
        resolveTapeViewAndGrab(totalWritten, avail, sAbs, eAbs, vS, vE);
        uint64_t viewSpan = (vE > vS) ? (vE - vS) : avail;
        if (viewSpan < (uint64_t)kTapeBars) { vS = totalWritten - avail; viewSpan = avail; }

        float peaks[kTapeBars]{};
        float maxPeak = 0.001f;
        for (int b = 0; b < kTapeBars; ++b)
        {
            uint64_t s = vS + (uint64_t)(((uint64_t)b * viewSpan) / (uint64_t)kTapeBars);
            uint64_t e = vS + (uint64_t)(((uint64_t)(b + 1) * viewSpan) / (uint64_t)kTapeBars);
            uint64_t span = e > s ? (e - s) : 1;
            uint64_t step = std::max<uint64_t>(1, span / 32);
            int32_t pk = 0;
            for (uint64_t f = s; f < e; f += step)
            {
                size_t idx = (size_t)(f % (uint64_t)historyCapFrames_) * 2;
                int32_t a = std::abs((int32_t)historyBuf_[idx + 0]);
                int32_t c = std::abs((int32_t)historyBuf_[idx + 1]);
                if (a > pk) pk = a;
                if (c > pk) pk = c;
            }
            peaks[b] = (float)pk / 32768.0f;
            if (peaks[b] > maxPeak) maxPeak = peaks[b];
        }
        float invMax = 1.0f / maxPeak;
        for (int b = 0; b < kTapeBars; ++b)
        {
            // Sharp transient contrast (pow 0.78, floor 0.025) so track gaps & loud sections read instantly!
            float mag = mpc::clamp(std::pow(peaks[b] * invMax, 0.78f), 0.025f, 1.0f);
            float v = 0.5f + 0.5f * mag;
            if (std::fabs(v - getNormalised(pTapeWave_[b])) >= 0.045f)
            {
                setNormalised(pTapeWave_[b], v);
                if (notifyHost) notifyHostParameterChanged(pTapeWave_[b]);
            }
        }
    }

    // FLIP: jumps to a fresh musical Grab spot in the RAM buffer (keeping all slices 100% linear!).
    // If no multi-window BT buffer exists yet, linearly shifts the starting slice offset on the current bank.
    void performFlipGrab(int64_t tNow)
    {
        const uint64_t totalWritten = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t avail = std::min<uint64_t>(totalWritten, (uint64_t)historyCapFrames_);
        static const int kBarCounts[5] = { 1, 2, 4, 8, 16 };
        const int bars = kBarCounts[mpc::clamp(getInt(pGrabBars_), 0, 4)];
        const double curBpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
        const double wantSec = std::min<double>((double)kMaxGrabSeconds, (double)bars * 4.0 * (60.0 / curBpm));
        const uint64_t grabFrames = (uint64_t)std::llround(wantSec * sr_);

        if (avail > grabFrames + (uint64_t)std::llround(2.0 * sr_))
        {
            const uint64_t oldestAbs = totalWritten - avail;
            const float curPos = mpc::clamp(get(pTapePos_), 0.0f, 1.0f);
            const float maxStartPos = mpc::clamp(1.0f - (float)grabFrames / (float)avail, 0.05f, 0.95f);
            const float minDist = std::max(0.08f, (float)grabFrames / (float)avail);

            // Evaluate 10 pseudo-random candidate START positions across the RAM buffer; pick a loud, non-overlapping spot!
            flipSeed_ = flipSeed_ * 1664525u + 1013904223u + (uint32_t)tNow;
            uint32_t rng = flipSeed_;
            float bestPos = curPos;
            double bestScore = -1.0;

            for (int c = 0; c < 10; ++c)
            {
                rng = rng * 1664525u + 1013904223u;
                float u = (float)((rng >> 8) & 0xFFFFFFu) / 16777215.0f;
                float candPos = u * maxStartPos;
                if (std::fabs(candPos - curPos) < minDist * 0.7f && c < 8)
                    continue;

                // Quick RMS energy probe FORWARD across [startAbs .. startAbs + grabFrames] so FLIP never lands on silence
                uint64_t startAbs = oldestAbs + (uint64_t)std::llround((double)candPos * (double)avail);
                uint64_t endAbs = std::min<uint64_t>(totalWritten, startAbs + grabFrames);
                uint64_t span = endAbs > startAbs ? (endAbs - startAbs) : 1;
                uint64_t step = std::max<uint64_t>(1, span / 64);
                double sumSq = 0.0;
                int probes = 0;
                for (uint64_t f = startAbs; f < endAbs; f += step)
                {
                    size_t idx = (size_t)(f % (uint64_t)historyCapFrames_) * 2;
                    float m = 0.5f * ((float)historyBuf_[idx] + (float)historyBuf_[idx + 1]) * (1.0f / 32768.0f);
                    sumSq += (double)(m * m);
                    ++probes;
                }
                double rms = probes > 0 ? std::sqrt(sumSq / (double)probes) : 0.0;
                double distBonus = std::min(1.0, (double)std::fabs(candPos - curPos) * 2.0);
                double score = rms * (0.6 + 0.4 * distBonus);
                if (score > bestScore)
                {
                    bestScore = score;
                    bestPos = candPos;
                }
            }

            // Move Tape Pos playhead + Amber Grab Window to the new spot (re-centering zoom if active) and Grab linearly!
            uint64_t newAnchor = oldestAbs + (uint64_t)std::llround((double)bestPos * (double)avail);
            float mappedPos = bestPos;
            int zoom = getInt(pTapeZoom_);
            if (zoom > 0)
            {
                uint64_t vS = 0, vE = 0;
                bts::computeZoomedTapeView(totalWritten, avail, newAnchor, zoom, sr_, vS, vE);
                tapeViewStartAbs_.store(vS, std::memory_order_release);
                tapeViewEndAbs_.store(vE, std::memory_order_release);
                if (vE > vS)
                    mappedPos = mpc::clamp((float)((double)(newAnchor > vS ? (newAnchor - vS) : 0u) / (double)(vE - vS)), 0.0f, 0.99f);
            }
            syncingTapePos_.store(true, std::memory_order_release);
            set(pTapePos_, mappedPos);
            notifyHostParameterChanged(pTapePos_);
            syncingTapePos_.store(false, std::memory_order_release);
            tapeAudRestart_.store(true, std::memory_order_release);
            updateTapeWaveformMeters(totalWritten, true);
            updateTapeGrabStartParam(true);
            performGrabFromHistory();
            triggerPulse(PulseFlip, 550);
            char fmsg[40];
            std::snprintf(fmsg, sizeof(fmsg), "FLIPPED %dB · %.1f BPM", bars, (double)get(pGrabBpm_));
            flashStatus(fmsg, 2400);
            return;
        }

        // Short/demo-bank fallback: shift start slice linearly (e.g. Pad A01 starts at Slice 2, 3, 4... in order)
        flipSeed_ += 1u;
        int bIdx = activeBank_.load(std::memory_order_acquire);
        recomputeSlicesIntoInactive(bIdx, getInt(pSliceMode_), getInt(pSlices_), get(pSense_), true);
        updateChopMarkerParams(true);
        triggerPulse(PulseFlip, 550);
        flashStatus("LINEAR SHIFT", 1500);
    }

    void performPurgeHistory()
    {
        // Pause history reads/writes on the audio thread briefly (live BT speaker & pads keep playing glitch-free!)
        purgeInProgress_.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        historyTotalWritten_.store(0, std::memory_order_release);
        pracBmLoopEnd_.store(0, std::memory_order_release);
        pracAlignedEnd_.store(0, std::memory_order_release);
        pracAlignedBpm_.store(0.0, std::memory_order_relaxed);
        pracWingCustom_.store(false, std::memory_order_release);
        pracInfoDirty_.store(true, std::memory_order_release);
        if (!historyBuf_.empty())
        {
#ifdef __linux__
            // Release physical RAM pages back to Linux OS immediately without changing virtual address!
            const size_t pageSize = (size_t)::sysconf(_SC_PAGESIZE);
            uintptr_t base = reinterpret_cast<uintptr_t>(historyBuf_.data());
            size_t totalBytes = historyBuf_.size() * sizeof(int16_t);
            uintptr_t alignedStart = (base + pageSize - 1) & ~(uintptr_t)(pageSize - 1);
            uintptr_t alignedEnd = (base + totalBytes) & ~(uintptr_t)(pageSize - 1);
            if (alignedEnd > alignedStart)
                ::madvise(reinterpret_cast<void*>(alignedStart), (size_t)(alignedEnd - alignedStart), MADV_DONTNEED);
            if (alignedStart > base)
                std::memset(reinterpret_cast<void*>(base), 0, (size_t)(alignedStart - base));
            if (base + totalBytes > alignedEnd)
                std::memset(reinterpret_cast<void*>(alignedEnd), 0, (size_t)(base + totalBytes - alignedEnd));
#else
            std::fill(historyBuf_.begin(), historyBuf_.end(), (int16_t)0);
#endif
        }

        purgeInProgress_.store(false, std::memory_order_release);

        // Reset CAPTURE tape waveform, Tape Pos -> LIVE, Grab Window, and History OLED readout
        for (int b = 0; b < kTapeBars; ++b)
        {
            setNormalised(pTapeWave_[b], 0.515f);
            notifyHostParameterChanged(pTapeWave_[b]);
        }
        syncingTapePos_.store(true, std::memory_order_release);
        set(pTapePos_, 1.0f);
        notifyHostParameterChanged(pTapePos_);
        syncingTapePos_.store(false, std::memory_order_release);
        tapeViewStartAbs_.store(0, std::memory_order_release);
        tapeViewEndAbs_.store(0, std::memory_order_release);
        tapeAudRestart_.store(true, std::memory_order_release);
        setNormalised(pHistFill_, 0.0f);
        notifyHostParameterChanged(pHistFill_);
        updateTapeGrabStartParam(true);
        notifyHostParameterChanged(pHistInfo_);

        flashStatus("BUFFER CLEARED", 2200);
        triggerPulse(PulsePurge, 600);
    }

    void performGrabFromHistory()
    {
        // This request runs later than the tap. Reject an empty grab before
        // touching the transport or pausing the source.
        const uint64_t totalWritten = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t avail = std::min<uint64_t>(totalWritten, (uint64_t)historyCapFrames_);
        if (avail < 4410)
        {
            flashStatus("No BT Audio", 2000);
            return;
        }

        // Stop auditions and pause the phone so the pads are ready to play.
        if (getBool(pTapePlay_))
        {
            set(pTapePlay_, 0.0f);
            notifyHostParameterChanged(pTapePlay_);
        }
        if (getBool(pPracLoop_))
        {
            syncingPracParams_.store(true, std::memory_order_release);
            set(pPracLoop_, 0.0f);
            notifyHostParameterChanged(pPracLoop_);
            syncingPracParams_.store(false, std::memory_order_release);
        }
        if (getBool(pSamplePlay_))
        {
            set(pSamplePlay_, 0.0f);
            notifyHostParameterChanged(pSamplePlay_);
        }
        btSink_.triggerPause();

        static const int kBarCounts[5] = { 1, 2, 4, 8, 16 };
        const int bars = kBarCounts[mpc::clamp(getInt(pGrabBars_), 0, 4)];
        const uint64_t oldestAbs = totalWritten - avail;

        // Resolve exact locked start/end from current zoom view & Tape Pos!
        uint64_t initStartAbs = 0, initEndAbs = 0, curVS = 0, curVE = 0;
        resolveTapeViewAndGrab(totalWritten, avail, initStartAbs, initEndAbs, curVS, curVE);
        const bool isLiveGrab = (curVE >= totalWritten && mpc::clamp(get(pTapePos_), 0.0f, 1.0f) >= 0.992f);

        // Stage 1 Beat Detection (Steady Interior Groove Focus):
        // Skip the first ~1.6 s (~Bar 1) when ample audio exists so a pickup fill never skews
        // tempo; analyze up to ~12 s with SuperFlux + Hybrid Tempogram + Ellis DP,
        // 100% independent of any prior Grab BPM knob value!
        const uint64_t skipBar1 = (uint64_t)std::llround(1.6 * sr_);
        const uint64_t grooveLen = (uint64_t)std::llround(12.0 * sr_);
        const uint64_t minGroove = (uint64_t)std::llround(5.0 * sr_);
        uint64_t probeStart = oldestAbs;
        uint64_t probeEnd = totalWritten;
        if (isLiveGrab)
        {
            const uint64_t backSpan = std::min<uint64_t>(avail, (uint64_t)std::llround(14.0 * sr_));
            uint64_t winStart = totalWritten - backSpan;
            if (backSpan >= skipBar1 + minGroove)
            {
                probeStart = winStart + skipBar1;
                probeEnd = std::min<uint64_t>(totalWritten, probeStart + grooveLen);
            }
            else
            {
                probeStart = winStart;
                probeEnd = totalWritten;
            }
        }
        else
        {
            uint64_t anchorAbs = initStartAbs;
            if (anchorAbs + skipBar1 + minGroove <= totalWritten)
            {
                probeStart = anchorAbs + skipBar1; // Skip Bar 1 -> analyze steady interior bars!
                probeEnd = std::min<uint64_t>(totalWritten, probeStart + grooveLen);
            }
            else
            {
                probeStart = anchorAbs;
                probeEnd = std::min<uint64_t>(totalWritten, anchorAbs + grooveLen);
                if (probeEnd - probeStart < minGroove && avail >= minGroove)
                {
                    probeEnd = totalWritten;
                    probeStart = totalWritten - std::min<uint64_t>(avail, grooveLen);
                }
            }
        }

        // Stage 1 Beat Detection: analyze steady groove, then size the forward bar grab!
        mpc::dsp::BeatAnalysisResult stage1Ba;
        if (getInt(pBpmMode_) == 0)
        {
            stage1Ba = analyzeBpmInHistoryRange(probeStart, probeEnd);
            if (stage1Ba.valid && stage1Ba.bpm >= 50.0f)
            {
                float est = mpc::clamp((float)(std::round((double)stage1Ba.bpm * 10.0) * 0.1), 50.0f, 200.0f);
                set(pGrabBpm_, est);
                notifyHostParameterChanged(pGrabBpm_);
            }
        }
        else if (getInt(pBpmMode_) == 1)
        {
            float pb = mpc::clamp((float)lastBpm_.load(std::memory_order_relaxed), 50.0f, 200.0f);
            set(pGrabBpm_, pb);
            notifyHostParameterChanged(pGrabBpm_);
        }

        uint64_t startAbs = 0, endAbs = 0, vS2 = 0, vE2 = 0;
        resolveTapeViewAndGrab(totalWritten, avail, startAbs, endAbs, vS2, vE2);

        // Downbeat ("The 1") Beat-Grid Lock:
        // On LIVE / Full / 1M, align grab start to the closest prior detected Beat 1 (via Beat-Synchronous
        // Chroma Harmonic Change + Bass Root Change + Kick/Snare Backbeat + Ellis DP) so Pad A01 = Beat 1.
        // On 15S surgical zoom, snap only to the nearest beat.
        const bool allowFullBarShift = (getInt(pTapeZoom_) != 2);
        const double grabBpmNow = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
        bts::DownbeatLockResult dbLock = bts::alignGrabToDownbeat(
            historyBuf_.data(), historyCapFrames_,
            startAbs, endAbs, oldestAbs, totalWritten,
            grabBpmNow, sr_, allowFullBarShift);
        if (dbLock.locked && dbLock.endAbs > dbLock.startAbs + 2048)
        {
            startAbs = dbLock.startAbs;
            endAbs = dbLock.endAbs;
        }
        else if (isLiveGrab && endAbs > startAbs + 4096)
        {
            uint64_t snapped = bts::snapToNearestTransient(historyBuf_.data(), historyCapFrames_,
                                                           startAbs, oldestAbs, totalWritten, sr_, 65.0);
            if (snapped < endAbs - 2048) startAbs = snapped;
        }
        uint64_t grabFrames = (endAbs > startAbs) ? (endAbs - startAbs) : 0;
        if (grabFrames < 2048) return;

        // Wait briefly if audio thread hasn't yet moved off inactive slot
        int cur = activeBank_.load(std::memory_order_acquire);
        int next = 1 - cur;
        for (int wait = 0; wait < 10 && audioSafeBank_.load(std::memory_order_acquire) != cur; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

        SampleBank& dst = banks_[next];
        dst.interleaved.resize((size_t)grabFrames * 2);
        for (uint64_t k = 0; k < grabFrames; ++k)
        {
            size_t hIdx = (size_t)((startAbs + k) % (uint64_t)historyCapFrames_) * 2;
            dst.interleaved[(size_t)k * 2 + 0] = historyBuf_[hIdx + 0];
            dst.interleaved[(size_t)k * 2 + 1] = historyBuf_[hIdx + 1];
        }
        dst.numFrames = (uint32_t)grabFrames;
        dst.sampleRate = (uint32_t)std::llround(sr_);
        dst.isUserCapture = true;

        // Stage 2 Beat Detection: refine BPM strictly on steady interior bars of this new GRAB
        // when >= 4 bars & >= 6 s exist, guarding against low-confidence short-loop overrides!
        if (getInt(pBpmMode_) == 0 && bars >= 4 && dst.numFrames >= (uint32_t)std::llround(6.0 * sr_))
        {
            const auto stage2Ba = analyzeBpmFromBuffer(dst, bars);
            const float curGrabBpm = get(pGrabBpm_);
            if (stage2Ba.valid && stage2Ba.bpm >= 50.0f && stage2Ba.confidence >= 0.42f)
            {
                const float grabBpm = mpc::clamp((float)(std::round((double)stage2Ba.bpm * 10.0) * 0.1), 50.0f, 200.0f);
                const bool fineRefine = (std::fabs(grabBpm - curGrabBpm) / std::max(50.0f, curGrabBpm)) <= 0.04f;
                const bool strongerLock = (!stage1Ba.valid || stage2Ba.confidence > stage1Ba.confidence + 0.08f);
                if ((fineRefine || strongerLock) && std::fabs(grabBpm - curGrabBpm) >= 0.2f)
                {
                    set(pGrabBpm_, grabBpm);
                    notifyHostParameterChanged(pGrabBpm_);

                    const double wantSec = std::min<double>((double)kMaxGrabSeconds, (double)bars * 4.0 * (60.0 / (double)grabBpm));
                    const uint64_t maxF = (uint64_t)kMaxGrabSeconds * (uint64_t)std::llround(sr_);
                    uint64_t refFrames = std::min<uint64_t>(avail, std::min<uint64_t>((uint64_t)std::llround(wantSec * sr_), maxF));
                    uint64_t refStart = startAbs;
                    uint64_t refEnd = refStart + refFrames;
                    if (refEnd > totalWritten)
                    {
                        refEnd = totalWritten;
                        refStart = (refEnd > oldestAbs + refFrames) ? (refEnd - refFrames) : oldestAbs;
                    }
                    bts::DownbeatLockResult dbRef = bts::alignGrabToDownbeat(
                        historyBuf_.data(), historyCapFrames_,
                        refStart, refEnd, oldestAbs, totalWritten,
                        (double)grabBpm, sr_, allowFullBarShift);
                    if (dbRef.locked && dbRef.endAbs > dbRef.startAbs + 2048)
                    {
                        dbLock = dbRef;
                        refStart = dbRef.startAbs;
                        refEnd = dbRef.endAbs;
                        refFrames = refEnd - refStart;
                    }
                    if (refFrames >= 2048)
                    {
                        dst.interleaved.resize((size_t)refFrames * 2);
                        for (uint64_t k = 0; k < refFrames; ++k)
                        {
                            size_t hIdx = (size_t)((refStart + k) % (uint64_t)historyCapFrames_) * 2;
                            dst.interleaved[(size_t)k * 2 + 0] = historyBuf_[hIdx + 0];
                            dst.interleaved[(size_t)k * 2 + 1] = historyBuf_[hIdx + 1];
                        }
                        dst.numFrames = (uint32_t)refFrames;
                    }
                }
            }
        }

        // Preserve untouched full-mix capture in cleanBank_, then apply active STEM FOCUS non-destructively!
        SampleBank captured = std::move(dst);
        applyStemFocusToBank(captured, dst);

        // Recompute linear slices for the new bank BEFORE making it active (reset per-slice edits)
        flipActive_.store(false, std::memory_order_relaxed);
        resetAllSliceEdits();
        int curSl = activeSlice_.load(std::memory_order_acquire);
        int nextSl = 1 - curSl;
        buildSlices(dst, getInt(pSliceMode_), getInt(pSlices_), get(pSense_), false, flipSeed_, slices_[nextSl]);

        {
            std::lock_guard<std::mutex> publish(stageMu_);
            cleanBank_ = std::move(captured);
            activeSlice_.store(nextSl, std::memory_order_release);
            activeBank_.store(next, std::memory_order_release);
        }
        grabGeneration_.fetch_add(1, std::memory_order_release);
        pracInfoDirty_.store(true, std::memory_order_release);
        updateWaveformMeters(dst, true);
        updateChopMarkerParams(true);
        updateTapeGrabStartParam(true);
        loadSliceIntoEditParams(0, true);
        exportInfoDirty_.store(true, std::memory_order_release);

        char msg[40];
        if (dbLock.locked)
            std::snprintf(msg, sizeof(msg), "GRAB %dB · %.1f BPM · %s", bars, (double)get(pGrabBpm_),
                          dbLock.downbeatLocked ? "BEAT 1" : "BEAT");
        else
            std::snprintf(msg, sizeof(msg), "GRAB %dB · %.1f BPM", bars, (double)get(pGrabBpm_));
        flashStatus(msg, 2400);
        triggerPulse(PulseGrab, 550);
    }

    void performNormalize()
    {
        int cur = activeBank_.load(std::memory_order_acquire);
        const SampleBank& src = banks_[cur];
        if (src.numFrames < 64 || src.interleaved.empty()) return;

        int32_t maxAbs = 0;
        for (int16_t s : src.interleaved)
        {
            int32_t a = std::abs((int32_t)s);
            if (a > maxAbs) maxAbs = a;
        }
        if (maxAbs < 32) return;

        const float gain = 30930.0f / (float)maxAbs; // target -0.5 dBFS
        int next = 1 - cur;
        for (int wait = 0; wait < 10 && audioSafeBank_.load(std::memory_order_acquire) != cur; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

        SampleBank& dst = banks_[next];
        dst.interleaved.resize(src.interleaved.size());
        for (size_t i = 0; i < src.interleaved.size(); ++i)
        {
            float v = (float)src.interleaved[i] * gain;
            dst.interleaved[i] = (int16_t)mpc::clamp((int)std::lrint(v), -32767, 32767);
        }
        dst.numFrames = src.numFrames;
        dst.sampleRate = src.sampleRate;
        dst.isUserCapture = src.isUserCapture;
        {
            std::lock_guard<std::mutex> publish(stageMu_);
            cleanBank_ = dst;
        }
        activeBank_.store(next, std::memory_order_release);
        grabGeneration_.fetch_add(1, std::memory_order_release);
        updateWaveformMeters(dst, true);
        flashStatus("NORMALIZED -0.5 dB", 2200);
        triggerPulse(PulseNorm, 520);
    }

    void updatePadCellParams(bool notifyHost)
    {
        const int bank = mpc::clamp(getInt(pExportBank_), 0, 3);
        const int targetPad = mpc::clamp(getInt(pTargetPad_) - 1, 0, kMaxSlices - 1);
        std::array<int, 16> states{};
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            for (int k = 0; k < 16; ++k)
            {
                int globalPad = bank * 16 + k;
                bool occ = (globalPad >= 0 && globalPad < kMaxSlices) && activeKitSlots_[(size_t)globalPad].active;
                bool isTgt = (globalPad == targetPad);
                states[(size_t)k] = (isTgt ? 2 : 0) + (occ ? 1 : 0);
            }
        }
        for (int k = 0; k < 16; ++k)
        {
            if (!notifyHost || getInt(pPadCell_[k]) != states[(size_t)k])
            {
                set(pPadCell_[k], (float)states[(size_t)k]);
                if (notifyHost) notifyHostParameterChanged(pPadCell_[k]);
            }
        }
    }

    void pushKitUndoLocked(int prevTargetPad)
    {
        KitSnapshot snap;
        snap.slots = activeKitSlots_;
        snap.kitName = activeKitName_;
        snap.kitDir = activeKitDir_;
        snap.padCount = activeKitPadCount_;
        snap.targetPad = prevTargetPad;
        if (kitUndoStack_.size() >= 8)
            kitUndoStack_.erase(kitUndoStack_.begin());
        kitUndoStack_.push_back(std::move(snap));
    }

    void performUndoPad()
    {
        KitSnapshot snap;
        std::array<bts::KitPadSlot, 64> currentSlots{};
        bool sameKit = false;
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            if (kitUndoStack_.empty())
            {
                flashStatus("NOTHING TO UNDO", 1800);
                triggerPulse(PulseUndo, 350);
                return;
            }
            snap = kitUndoStack_.back();
            sameKit = !snap.kitName.empty() && snap.kitName == activeKitName_ && snap.kitDir == activeKitDir_;
            if (sameKit) currentSlots = activeKitSlots_;
        }

        // Undoing New Kit just reselects the previous kit. Undoing Add Kit changes
        // the file, so verify the destination and finish writing before popping history.
        if (sameKit)
        {
            const auto dest = bts::resolveExportDir(getInt(pExportDest_) == 0, getInt(pExportPath_), false);
            const std::string path = snap.kitDir + "/" + snap.kitName + ".xpm";
            if (!bts::canReuseKit(dest.dir, snap.kitDir, snap.kitName, snap.slots)
                || !bts::writeKitProgramXpm(path, snap.kitName, snap.slots, &currentSlots))
            {
                flashStatus("UNDO FAILED: CHECK KIT/DRIVE", 2600);
                triggerPulse(PulseUndo, 350);
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            kitUndoStack_.pop_back();
            activeKitSlots_ = snap.slots;
            activeKitName_ = snap.kitName;
            activeKitDir_ = snap.kitDir;
            activeKitPadCount_ = snap.padCount;
        }

        int tgt = mpc::clamp(snap.targetPad, 0, kMaxSlices - 1);
        syncingExportPad_.store(true, std::memory_order_release);
        set(pTargetPad_, (float)(tgt + 1));
        set(pExportBank_, (float)(tgt / 16));
        set(pExportBankPad_, (float)(tgt % 16));
        notifyHostParameterChanged(pTargetPad_);
        notifyHostParameterChanged(pExportBank_);
        notifyHostParameterChanged(pExportBankPad_);
        syncingExportPad_.store(false, std::memory_order_release);

        updatePadCellParams(true);
        notifyHostParameterChanged(pExportPreview_);
        notifyHostParameterChanged(pExportKitInfo_);
        notifyHostParameterChanged(pKitCountInfo_);
        flashStatus("UNDID LAST PAD", 2200);
        triggerPulse(PulseUndo, 500);
    }

    void performExportKit()
    {
        const int mode = getInt(pExportMode_);         // 0=Kit(Grab), 1=Pad, 2=Full
        const int target = getInt(pExportTarget_);     // 0=New Kit, 1=Add Kit, 2=WAV Only
        const bool fullGrab = (getInt(pPadAudioMode_) == 0);
        const int startPad = mpc::clamp(getInt(pTargetPad_) - 1, 0, kMaxSlices - 1);
        const bool choke = (getInt(pExportChoke_) == 0);
        const bool preferExternal = (getInt(pExportDest_) == 0);
        const int pathPreset = mpc::clamp(getInt(pExportPath_), 0, 3);
        const bool useKitSubdir = (getInt(pExportFolder_) == 0);
        const int bpmInt = mpc::clamp((int)std::lround(get(pGrabBpm_)), 40, 240);
        std::string trackTok = bts::sanitizeFileToken(btSink_.trackTitle(), 18);
        if (trackTok.empty()) trackTok = "bt";

        auto showExportConfirm = [&](const bts::ExportDestination& dest, const std::string& whatStr,
                                     const std::string& targetDir) {
            const auto nicePath = bts::formatHumanExportPath(dest, targetDir);
            {
                std::lock_guard<std::mutex> lk(kitMu_);
                exportCfmWhat_ = whatStr;
                exportCfmPath_ = nicePath;
                exportPathOffset_ = 0;
                cachedDriveLabel_ = dest.label();
            }
            nextExportPageMs_ = nicePath.size() > 31 ? nowMs() + 3000 : 0;
            flashStatus(dest.savedStatus(preferExternal, whatStr), 3200);
            staleConfirmation_.store(false, std::memory_order_release);
            set(pExportCfmShow_, 1.0f);
            notifyHostParameterChanged(pExportDrive_);
            notifyHostParameterChanged(pExportCfmWhat_);
            notifyHostParameterChanged(pExportCfmPath_);
            notifyHostParameterChanged(pExportCfmShow_);
        };

        triggerPulse(PulseExport, 3000);
        flashStatus(mode == 2 ? "EXPORTING BUFFER..." : (mode == 1 ? "EXPORTING PAD..." : "EXPORTING KIT..."), 3000);

        char prefixBuf[64];

        // --- SOURCE 2: Full RAM buffer WAV (zero-copy 2-chunk ring writer) ---
        if (mode == 2)
        {
            const uint64_t totalWritten = historyTotalWritten_.load(std::memory_order_acquire);
            const uint64_t avail = std::min<uint64_t>(totalWritten, (uint64_t)historyCapFrames_);
            if (avail < 4410 || historyBuf_.empty())
            {
                flashStatus("EMPTY BUFFER", 2200);
                triggerPulse(PulseExport, 350);
                return;
            }
            uint64_t oldestAbs = totalWritten - avail;
            std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_Full", trackTok.c_str(), bpmInt);
            const auto dest = bts::resolveExportDir(preferExternal, pathPreset);
            const auto saved = bts::exportRingBufferWav(dest.dir, historyBuf_.data(), historyCapFrames_,
                                                        oldestAbs, (size_t)avail, (uint32_t)std::llround(sr_), prefixBuf);
            if (!saved.empty()) showExportConfirm(dest, "BUFFER WAV: " + saved, dest.dir);
            else flashStatus(dest.dir.empty() ? "NO WRITABLE DRIVE" : "EXPORT ERR", 3200);
            triggerPulse(PulseExport, 650);
            exportInfoDirty_.store(true, std::memory_order_release);
            return;
        }

        const int bIdx = activeBank_.load(std::memory_order_acquire);
        const SampleBank& rawBank = banks_[bIdx];
        const SliceTable& st = slices_[activeSlice_.load(std::memory_order_acquire)];
        if (rawBank.numFrames == 0 || rawBank.interleaved.empty())
        {
            flashStatus("EMPTY SAMPLE BANK", 2200);
            triggerPulse(PulseExport, 350);
            return;
        }

        // Apply whole-sample character FX from SAMPLE tab ("What You Hear = What You Export"):
        //   - Sampling STEM FOCUS + STEM AMT are ALREADY baked non-destructively into rawBank!
        //   - LP Filter (Cutoff/Reso), Drive, and Lo-Fi are rendered offline when non-neutral.
        //   - Global Sample Pitch + Fine combine cleanly with per-slice Pitch in .xpm kits (and bake
        //     offline into WAV-only exports so standalone WAVs match what you hear!).
        //   - PRACTICE speed/pitch/stem are 100% DECOUPLED and never leak into EXPORT!
        SampleBank fxRenderedBank;
        const bool smplToneOn = getBool(pSampleRow0On_);
        const bool smplFxOn   = getBool(pSampleRow1On_);
        bts::SampleFxParams sampleFx;
        if (smplFxOn)
        {
            sampleFx.cutoffHz = get(pCutoff_);
            sampleFx.resoPct  = get(pReso_);
            sampleFx.drivePct = get(pDrive_);
            sampleFx.lofiPct  = get(pLofi_);
        }
        const float globalSamplePitch = smplToneOn ? (get(pPitch_) + get(pFine_) * 0.01f) : 0.0f;
        const bool needSampleFx = !sampleFx.isBypassed();
        const bool needWavPitchBake = (target == 2) && (std::fabs(globalSamplePitch) > 0.01f);
        const bool hasSampleFx = needSampleFx || needWavPitchBake;
        if (hasSampleFx)
        {
            std::vector<int16_t> stage1;
            if (needSampleFx)
                bts::renderSampleFxOffline(rawBank.interleaved.data(), rawBank.numFrames,
                                           (double)rawBank.sampleRate, sampleFx, stage1);
            else
                stage1 = rawBank.interleaved;

            if (needWavPitchBake)
            {
                std::vector<int16_t> stage2;
                if (mpc::dsp::TimeStretchEngine::renderOffline(stage1.data(), stage1.size() / 2,
                                                               (double)rawBank.sampleRate, 1.0f, globalSamplePitch, stage2))
                    stage1 = std::move(stage2);
            }
            fxRenderedBank.interleaved = std::move(stage1);
            fxRenderedBank.numFrames = (uint32_t)(fxRenderedBank.interleaved.size() / 2);
            fxRenderedBank.sampleRate = rawBank.sampleRate;
            fxRenderedBank.isUserCapture = true;
        }
        const SampleBank& bank = hasSampleFx ? fxRenderedBank : rawBank;

        const auto dest = bts::resolveExportDir(preferExternal, pathPreset);
        const auto& baseDir = dest.dir;
        if (baseDir.empty())
        {
            flashStatus("NO WRITABLE DRIVE", 2500);
            triggerPulse(PulseExport, 350);
            return;
        }

        const float sTrim = mpc::clamp(get(pStartTrim_) * 0.01f, 0.0f, 0.90f);
        const float eTrim = mpc::clamp(get(pEndTrim_) * 0.01f, 0.10f, 1.0f);
        const uint32_t curGen = grabGeneration_.load(std::memory_order_acquire);

        // Only Add Kit may reuse a WAV already referenced by that verified program.
        // A standalone export must write a new file even after a drive swap at the same path.
        auto ensureFullGrabWavIn = [&](const std::string& targetDir, std::string& outBase, std::string& outFile,
                                       const std::array<bts::KitPadSlot, 64>* previous = nullptr) -> bool {
            if (previous && !hasSampleFx && cachedGrabWavGen_ == curGen && cachedGrabWavDir_ == targetDir
                && std::any_of(previous->begin(), previous->end(), [&](const auto& slot) {
                    return slot.active && slot.wavFileName == cachedGrabWavFile_;
                }))
            {
                outBase = cachedGrabWavBase_;
                outFile = cachedGrabWavFile_;
                return true;
            }
            std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm", trackTok.c_str(), bpmInt);
            if (!bts::writeUniqueWavFile(targetDir, prefixBuf, bank.interleaved.data(), bank.numFrames, bank.sampleRate,
                                         outBase, outFile))
                return false;
            if (target != 2 && !hasSampleFx)
            {
                cachedGrabWavGen_ = curGen;
                cachedGrabWavDir_ = targetDir;
                cachedGrabWavBase_ = outBase;
                cachedGrabWavFile_ = outFile;
            }
            return true;
        };

        // --- TARGET 2: WAV ONLY (drop directly onto any existing MPC Drum Track pad!) ---
        if (target == 2)
        {
            if (mode == 1) // Single selected pad WAV
            {
                int slIdx = mpc::clamp(getInt(pEditSlice_) - 1, 0, std::max(0, st.count - 1));
                uint32_t s = 0, e = 0;
                resolveSliceBounds(slIdx, bank, st, sTrim, eTrim, s, e);
                if (e <= s + 16 || e > bank.numFrames) { flashStatus("EMPTY PAD SLICE", 2200); triggerPulse(PulseExport, 350); return; }
                std::string bName, wName;
                bool ok = false;
                if (fullGrab)
                    ok = ensureFullGrabWavIn(baseDir, bName, wName);
                else
                {
                    std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_S%02d", trackTok.c_str(), bpmInt, slIdx + 1);
                    ok = bts::writeTrimmedWavFile(baseDir, prefixBuf, bank.interleaved.data() + (size_t)s * 2,
                                                  (size_t)(e - s), bank.sampleRate, bName, wName);
                }
                if (ok) showExportConfirm(dest, "PAD WAV: " + wName, baseDir);
                else flashStatus("EXPORT ERR", 3200);
            }
            else // Full Grab WAV (or individual trimmed stems)
            {
                std::string bName, wName;
                bool ok = true;
                if (fullGrab)
                    ok = ensureFullGrabWavIn(baseDir, bName, wName);
                else
                {
                    std::string stemDir = baseDir;
                    if (useKitSubdir)
                    {
                        std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_Stems", trackTok.c_str(), bpmInt);
                        std::string stemFolder = bts::pickUniqueKitName(baseDir, prefixBuf, true);
                        stemDir = bts::resolveKitExportDir(baseDir, stemFolder, true);
                        if (stemDir.empty())
                        {
                            flashStatus("STEMS FOLDER ERR", 2500);
                            triggerPulse(PulseExport, 350);
                            return;
                        }
                    }
                    int written = 0;
                    for (int p = 0; p < st.count; ++p)
                    {
                        int slIdx = st.padMap[(size_t)p];
                        uint32_t s = 0, e = 0;
                        resolveSliceBounds(slIdx, bank, st, sTrim, eTrim, s, e);
                        if (e <= s + 16 || e > bank.numFrames) continue;
                        std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_S%02d", trackTok.c_str(), bpmInt, p + 1);
                        if (!bts::writeTrimmedWavFile(stemDir, prefixBuf, bank.interleaved.data() + (size_t)s * 2,
                                                      (size_t)(e - s), bank.sampleRate, bName, wName))
                        {
                            ok = false;
                            break;
                        }
                        ++written;
                    }
                    if (ok && written > 0)
                        showExportConfirm(dest, std::to_string(written) + " TRIMMED SLICE WAVS", stemDir);
                    else flashStatus(written > 0 ? "INCOMPLETE WAV EXPORT" : "EXPORT ERR", 3200);
                    triggerPulse(PulseExport, 650);
                    exportInfoDirty_.store(true, std::memory_order_release);
                    return;
                }
                if (ok) showExportConfirm(dest, "GRAB WAV: " + wName, baseDir);
                else flashStatus("EXPORT ERR", 3200);
            }
            triggerPulse(PulseExport, 650);
            exportInfoDirty_.store(true, std::memory_order_release);
            return;
        }

        // --- TARGET 0 (NEW KIT) or TARGET 1 (ADD TO ACTIVE KIT) -> Write .xpm Drum Program! ---
        std::array<bts::KitPadSlot, 64> previousSlots{};
        std::string kitBaseName;
        std::string kitDir;

        if (target == 1)
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            previousSlots = activeKitSlots_;
            kitBaseName = activeKitName_;
            kitDir = activeKitDir_;
        }
        const bool updating = !kitBaseName.empty() || !kitDir.empty();
        if (!updating)
        {
            std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm", trackTok.c_str(), bpmInt);
            kitBaseName = bts::pickUniqueKitName(baseDir, prefixBuf, useKitSubdir);
            kitDir = bts::resolveKitExportDir(baseDir, kitBaseName, useKitSubdir);
            if (kitDir.empty())
            {
                flashStatus("KIT NAME/FOLDER ERR", 2500);
                triggerPulse(PulseExport, 350);
                return;
            }
        }
        const std::string kitXpmPath = kitDir + "/" + kitBaseName + ".xpm";
        if (updating && (!bts::canReuseKit(baseDir, kitDir, kitBaseName, previousSlots)
            || !bts::kitFileMatches(kitXpmPath, bts::kitProgramXml(kitBaseName, previousSlots))))
        {
            flashStatus("CHECK KIT/DRIVE OR NEW KIT", 3000);
            triggerPulse(PulseExport, 350);
            return;
        }
        auto kitSlots = previousSlots;

        // Write audio WAV(s) and populate target pad slot(s)
        std::string sharedBase, sharedFile;
        if (fullGrab)
        {
            if (!ensureFullGrabWavIn(kitDir, sharedBase, sharedFile, updating ? &previousSlots : nullptr))
            {
                flashStatus("WAV WRITE ERR", 2500);
                triggerPulse(PulseExport, 350);
                return;
            }
        }

        int assignedCount = 0;
        if (mode == 1) // Single selected Slice -> Target Pad (A01..D16)
        {
            int slIdx = mpc::clamp(getInt(pEditSlice_) - 1, 0, std::max(0, st.count - 1));
            uint32_t s = 0, e = 0;
            resolveSliceBounds(slIdx, bank, st, sTrim, eTrim, s, e);
            if (e <= s + 16 || e > bank.numFrames)
            {
                flashStatus("EMPTY PAD SLICE", 2200);
                triggerPulse(PulseExport, 350);
                return;
            }
            const AtomicSliceEdit& ed = sliceEdits_[(size_t)mpc::clamp(slIdx, 0, kMaxSlices - 1)];
            bts::KitPadSlot slot;
            slot.active = true;
            slot.pitchSemis = mpc::clamp(globalSamplePitch + ed.pitchSemis.load(std::memory_order_relaxed), -36.0f, 36.0f);
            slot.levelDb = ed.levelDb.load(std::memory_order_relaxed);
            slot.reverse = ed.reverse.load(std::memory_order_relaxed);
            slot.loop = ed.loop.load(std::memory_order_relaxed);
            slot.chokeGroup = choke;
            if (fullGrab)
            {
                slot.sampleBaseName = sharedBase;
                slot.wavFileName = sharedFile;
                slot.startFrame = s;
                slot.endFrame = e;
            }
            else
            {
                std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_S%02d", trackTok.c_str(), bpmInt, slIdx + 1);
                if (!bts::writeTrimmedWavFile(kitDir, prefixBuf, bank.interleaved.data() + (size_t)s * 2,
                                              (size_t)(e - s), bank.sampleRate, slot.sampleBaseName, slot.wavFileName))
                {
                    flashStatus("WAV WRITE ERR", 2500);
                    triggerPulse(PulseExport, 350);
                    return;
                }
                slot.startFrame = 0;
                slot.endFrame = e - s;
            }
            kitSlots[(size_t)startPad] = slot;
            assignedCount = 1;
        }
        else // All active slices -> starting at Target Pad (e.g. A01..A16, or B01..B16!)
        {
            for (int p = 0; p < st.count && (startPad + p) < kMaxSlices; ++p)
            {
                int slIdx = st.padMap[(size_t)p];
                uint32_t s = 0, e = 0;
                resolveSliceBounds(slIdx, bank, st, sTrim, eTrim, s, e);
                if (e <= s + 16 || e > bank.numFrames) continue;
                const AtomicSliceEdit& ed = sliceEdits_[(size_t)mpc::clamp(slIdx, 0, kMaxSlices - 1)];
                bts::KitPadSlot slot;
                slot.active = true;
                slot.pitchSemis = mpc::clamp(globalSamplePitch + ed.pitchSemis.load(std::memory_order_relaxed), -36.0f, 36.0f);
                slot.levelDb = ed.levelDb.load(std::memory_order_relaxed);
                slot.reverse = ed.reverse.load(std::memory_order_relaxed);
                slot.loop = ed.loop.load(std::memory_order_relaxed);
                slot.chokeGroup = choke;
                if (fullGrab)
                {
                    slot.sampleBaseName = sharedBase;
                    slot.wavFileName = sharedFile;
                    slot.startFrame = s;
                    slot.endFrame = e;
                }
                else
                {
                    std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_S%02d", trackTok.c_str(), bpmInt, p + 1);
                    if (!bts::writeTrimmedWavFile(kitDir, prefixBuf, bank.interleaved.data() + (size_t)s * 2,
                                                  (size_t)(e - s), bank.sampleRate, slot.sampleBaseName, slot.wavFileName))
                    {
                        flashStatus("INCOMPLETE KIT: WAV WRITE ERR", 2500);
                        triggerPulse(PulseExport, 350);
                        return;
                    }
                    slot.startFrame = 0;
                    slot.endFrame = e - s;
                }
                kitSlots[(size_t)(startPad + p)] = slot;
                ++assignedCount;
            }
        }

        if (assignedCount == 0 || !bts::writeKitProgramXpm(kitXpmPath, kitBaseName, kitSlots,
                                                           updating ? &previousSlots : nullptr))
        {
            flashStatus("XPM WRITE ERR", 2500);
            triggerPulse(PulseExport, 350);
            return;
        }

        int totalLoadedPads = 0;
        for (const auto& sl : kitSlots) if (sl.active) ++totalLoadedPads;
        {
            std::lock_guard<std::mutex> lk(kitMu_);
            pushKitUndoLocked(startPad);
            activeKitSlots_ = kitSlots;
            activeKitName_ = kitBaseName;
            activeKitDir_ = kitDir;
            activeKitPadCount_ = totalLoadedPads;
        }

        // Auto-advance Target Pad +1 after single-pad ADD KIT export so rapid pad-by-pad building is effortless!
        if (mode == 1 && target == 1 && startPad + 1 < kMaxSlices)
        {
            int nextPad = startPad + 1;
            syncingExportPad_.store(true, std::memory_order_release);
            set(pTargetPad_, (float)(nextPad + 1));
            set(pExportBank_, (float)(nextPad / 16));
            set(pExportBankPad_, (float)(nextPad % 16));
            notifyHostParameterChanged(pTargetPad_);
            notifyHostParameterChanged(pExportBank_);
            notifyHostParameterChanged(pExportBankPad_);
            syncingExportPad_.store(false, std::memory_order_release);
        }

        updatePadCellParams(true);

        char cfmWhat[64];
        if (mode == 1)
        {
            std::snprintf(cfmWhat, sizeof(cfmWhat), "PAD %s -> %s.xpm (%d TOTAL)",
                          formatPadName(startPad).c_str(), kitBaseName.c_str(), totalLoadedPads);
        }
        else
        {
            std::snprintf(cfmWhat, sizeof(cfmWhat), "KIT: %s.xpm (%d PADS)", kitBaseName.c_str(), totalLoadedPads);
        }
        showExportConfirm(dest, cfmWhat, kitDir);
        triggerPulse(PulseExport, 650);
        exportInfoDirty_.store(true, std::memory_order_release);
    }

    // -----------------------------------------------------------------------
    // Practice Studio Helpers (Worker & Display Formatting)
    // -----------------------------------------------------------------------
    void updateBookmarkStateParams(bool notifyHost)
    {
        int states[4]{};
        {
            std::lock_guard<std::mutex> lk(pracMu_);
            for (int i = 0; i < 4; ++i)
                states[i] = bmBank_.visualState(i);
        }
        for (int i = 0; i < 4; ++i)
        {
            if (!notifyHost || getInt(pPracBmState_[i]) != states[i])
            {
                set(pPracBmState_[i], (float)states[i]);
                if (notifyHost) notifyHostParameterChanged(pPracBmState_[i]);
            }
        }
    }

    void performExportPracticeLoop()
    {
        if (purgeInProgress_.load(std::memory_order_acquire) || historyBuf_.empty() || historyCapFrames_ == 0)
        {
            flashStatus("EMPTY BUFFER", 2000);
            return;
        }
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < 4410)
        {
            flashStatus("NO BT AUDIO TO EXPORT", 2000);
            return;
        }
        const uint64_t oldestAbs = tw - av;
        uint64_t loopS = 0, loopE = 0, vS = 0, vE = 0;
        const double loopBpm = resolveActivePracticeLoop(tw, av, loopS, loopE, vS, vE);
        if (loopE <= loopS + 2048)
        {
            flashStatus("NO PRACTICE LOOP", 2000);
            return;
        }
        if (loopS < oldestAbs) loopS = oldestAbs;
        if (loopE > tw) loopE = tw;
        if (loopE <= loopS + 2048)
        {
            flashStatus("LOOP TOO SHORT", 2000);
            return;
        }
        // Cap single practice loop export at 90s so offline time-stretch finishes briskly on ARM
        const uint64_t maxFrames = (uint64_t)std::llround(sr_ * 90.0);
        if (loopE - loopS > maxFrames)
            loopE = loopS + maxFrames;

        const size_t numFrames = (size_t)(loopE - loopS);
        std::vector<int16_t> pcm(numFrames * 2, 0);
        for (size_t i = 0; i < numFrames; ++i)
        {
            const size_t hIdx = (size_t)((loopS + (uint64_t)i) % (uint64_t)historyCapFrames_) * 2;
            pcm[i * 2 + 0] = historyBuf_[hIdx + 0];
            pcm[i * 2 + 1] = historyBuf_[hIdx + 1];
        }

        flashStatus("EXPORTING LOOP...", 3000);

        const auto focusMode = (mpc::dsp::StemFocusMode)mpc::clamp(getInt(pPracFocus_), 0, 7);
        const float focusAmt = mpc::clamp(get(pPracFocusAmt_) * 0.01f, 0.0f, 1.0f);
        if (focusMode != mpc::dsp::StemFocusMode::Full && focusAmt > 0.005f)
        {
            std::vector<int16_t> focused;
            mpc::dsp::StemFocusProcessor::renderOffline(pcm.data(), pcm.size() / 2, sr_, focusMode, focusAmt, focused);
            if (!focused.empty())
                pcm = std::move(focused);
        }

        const float pSpd = mpc::clamp(get(pPracSpeed_) * 0.01f, 0.50f, 1.30f);
        const float octUp = mpc::dsp::StemFocusProcessor::modeWantsOctaveUp(focusMode) ? 12.0f : 0.0f;
        const float pSemis = (float)getInt(pPracPitch_) + octUp + (float)getInt(pPracFine_) * 0.01f;
        if (std::fabs(pSpd - 1.0f) > 0.005f || std::fabs(pSemis) > 0.01f)
        {
            std::vector<int16_t> stretched;
            if (mpc::dsp::TimeStretchEngine::renderOffline(pcm.data(), pcm.size() / 2, sr_, pSpd, pSemis, stretched)
                && !stretched.empty())
            {
                pcm = std::move(stretched);
            }
        }

        const bool preferExternal = (getInt(pExportDest_) == 0);
        const int pathPreset = mpc::clamp(getInt(pExportPath_), 0, 3);
        const auto dest = bts::resolveExportDir(preferExternal, pathPreset);
        const auto& baseDir = dest.dir;
        if (baseDir.empty())
        {
            flashStatus("NO WRITABLE DRIVE", 2500);
            return;
        }

        std::string trackTok = bts::sanitizeFileToken(btSink_.trackTitle(), 18);
        if (trackTok.empty()) trackTok = "BT_Loop";
        const int bpmInt = (int)std::lround(loopBpm);
        static constexpr const char* kStemTok[8] = {
            "", "_NoVoc", "_Vocals", "_NoBass", "_Bass", "_Bass8v", "_Drums", "_NoDrm"
        };
        char prefixBuf[80];
        std::snprintf(prefixBuf, sizeof(prefixBuf), "%s_%dbpm_Prac%d%s",
                      trackTok.c_str(), bpmInt, (int)std::lround(pSpd * 100.0f),
                      kStemTok[mpc::clamp((int)focusMode, 0, 7)]);

        std::string outBase, outFile;
        const bool ok = bts::writeUniqueWavFile(baseDir, prefixBuf, pcm.data(), pcm.size() / 2,
                                                (uint32_t)std::llround(sr_), outBase, outFile);
        if (ok)
        {
            flashStatus(dest.savedStatus(preferExternal, outFile), 3200);
            exportInfoDirty_.store(true, std::memory_order_release);
        }
        else
        {
            flashStatus("LOOP EXPORT ERR", 2500);
        }
    }

    void applyStemFocusToBank(const SampleBank& src, SampleBank& dst) const
    {
        dst.sampleRate = src.sampleRate;
        dst.isUserCapture = src.isUserCapture;
        if (src.interleaved.empty() || src.numFrames < 64)
        {
            dst.interleaved = src.interleaved;
            dst.numFrames = src.numFrames;
            return;
        }
        // Decoupled v3.3: reads dedicated SAMPLE tab Stem Focus + Stem Amt (bypassed cleanly if Row 0 is OFF!)
        if (!getBool(pSampleRow0On_))
        {
            dst.interleaved = src.interleaved;
            dst.numFrames = src.numFrames;
            return;
        }
        const auto focusMode = (mpc::dsp::StemFocusMode)mpc::clamp(getInt(pSampleStem_), 0, 7);
        const float focusAmt = mpc::clamp(get(pSampleStemAmt_) * 0.01f, 0.0f, 1.0f);
        if (focusMode == mpc::dsp::StemFocusMode::Full || focusAmt <= 0.005f)
        {
            dst.interleaved = src.interleaved;
            dst.numFrames = src.numFrames;
            return;
        }
        std::vector<int16_t> focused;
        mpc::dsp::StemFocusProcessor::renderOffline(src.interleaved.data(), src.numFrames,
                                                    (double)src.sampleRate, focusMode, focusAmt, focused);
        if (mpc::dsp::StemFocusProcessor::modeWantsOctaveUp(focusMode))
        {
            std::vector<int16_t> octUp;
            if (mpc::dsp::TimeStretchEngine::renderOffline(focused.data(), focused.size() / 2,
                                                           (double)src.sampleRate, 1.0f, 12.0f, octUp))
                focused = std::move(octUp);
        }
        dst.interleaved = std::move(focused);
        dst.numFrames = (uint32_t)(dst.interleaved.size() / 2);
    }

    void rerenderActiveBankWithStemFocus()
    {
        if (cleanBank_.interleaved.empty() || cleanBank_.numFrames < 64) return;
        SampleBank rendered;
        applyStemFocusToBank(cleanBank_, rendered);
        if (rendered.numFrames < 64) return;

        int cur = activeBank_.load(std::memory_order_acquire);
        int next = 1 - cur;
        for (int wait = 0; wait < 10 && audioSafeBank_.load(std::memory_order_acquire) != cur; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

        banks_[next] = std::move(rendered);
        activeBank_.store(next, std::memory_order_release);
        grabGeneration_.fetch_add(1, std::memory_order_release);
        updateWaveformMeters(banks_[next], true);
        exportInfoDirty_.store(true, std::memory_order_release);
        notifyHostParameterChanged(pSampleInfo_);

        static constexpr const char* kFocusNames[8] = {
            "FULL MIX", "NO VOCALS", "VOCALS", "NO BASS", "BASS+", "BASS +1 OCT", "DRUMS", "NO DRUMS"
        };
        char msg[32];
        if (!getBool(pSampleRow0On_))
            std::snprintf(msg, sizeof(msg), "SAMPLE TONE: BYPASS");
        else
            std::snprintf(msg, sizeof(msg), "SAMPLE STEM: %s", kFocusNames[mpc::clamp(getInt(pSampleStem_), 0, 7)]);
        flashStatus(msg, 1500);
    }

    void alignPracticeLoopToBeat1()
    {
        if (historyCapFrames_ == 0) return;
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < (uint64_t)std::llround(sr_ * 2.0)) return;
        const uint64_t oldest = tw - av;

        uint64_t sA = 0, eA = 0, vS = 0, vE = 0;
        resolveTapeViewAndGrab(tw, av, sA, eA, vS, vE);
        if (eA <= sA + 4096) return;

        // Run full Beat-1 downbeat lock + BPM refinement on the Practice loop so Click & Gap-Drop lock dead-on!
        const double curBpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
        const auto ba = analyzeBpmInHistoryRange(sA, eA);
        double useBpm = curBpm;
        if (getInt(pBpmMode_) == 0 && ba.valid && ba.bpm >= 50.0f && ba.bpm <= 200.0f && ba.confidence >= 0.35f)
        {
            useBpm = std::round((double)ba.bpm * 10.0) * 0.1;
            if (std::fabs(useBpm - curBpm) >= 0.2)
            {
                set(pGrabBpm_, (float)useBpm);
                notifyHostParameterChanged(pGrabBpm_);
            }
        }

        const auto dbLock = bts::alignGrabToDownbeat(
            historyBuf_.data(), historyCapFrames_,
            sA, eA, oldest, tw, useBpm, sr_, /*allowFullBarShift=*/true);
        if (dbLock.locked && dbLock.endAbs > dbLock.startAbs + 4096)
        {
            sA = dbLock.startAbs;
            eA = dbLock.endAbs;
            if (getInt(pBpmMode_) == 0 && dbLock.refinedBpm >= 50.0 && dbLock.refinedBpm <= 200.0)
                useBpm = dbLock.refinedBpm;
        }

        pracAlignedStart_.store(sA, std::memory_order_release);
        pracAlignedEnd_.store(eA, std::memory_order_release);
        pracAlignedBpm_.store(useBpm, std::memory_order_relaxed);
        syncPracWingParamsFromAbs(sA, eA, true);
        pracInfoDirty_.store(true, std::memory_order_release);
    }

    void syncPracWingParamsFromAbs(uint64_t startAbs, uint64_t endAbs, bool notifyHost, bool forceNotify = false)
    {
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < 4410 || endAbs <= startAbs) return;

        uint64_t dummyS = 0, dummyE = 0, vS = 0, vE = 0;
        resolveTapeViewAndGrab(tw, av, dummyS, dummyE, vS, vE);
        if (vE <= vS + 1) return;

        const double vSpan = (double)(vE - vS);
        float sN = mpc::clamp((float)((double)(startAbs > vS ? (startAbs - vS) : 0u) / vSpan), 0.0f, 0.985f);
        float eN = mpc::clamp((float)((double)(endAbs > vS ? (endAbs - vS) : 1u) / vSpan), sN + 0.015f, 1.0f);

        syncingPracWings_.store(true, std::memory_order_release);
        if (forceNotify || !notifyHost || std::fabs(sN - getNormalised(pPracLoopStart_)) >= 0.001f)
        {
            setNormalised(pPracLoopStart_, sN);
            if (notifyHost) notifyHostParameterChanged(pPracLoopStart_);
        }
        if (forceNotify || !notifyHost || std::fabs(eN - getNormalised(pPracLoopEnd_)) >= 0.001f)
        {
            setNormalised(pPracLoopEnd_, eN);
            if (notifyHost) notifyHostParameterChanged(pPracLoopEnd_);
        }
        const float panN = mpc::clamp(0.5f * (sN + eN), 0.0f, 1.0f);
        if (forceNotify || !notifyHost || std::fabs(panN - getNormalised(pPracLoopPan_)) >= 0.001f)
        {
            setNormalised(pPracLoopPan_, panN);
            if (notifyHost) notifyHostParameterChanged(pPracLoopPan_);
        }
        syncingPracWings_.store(false, std::memory_order_release);
    }

    void snapPracticeWingsToBeats()
    {
        if (historyCapFrames_ == 0) return;
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < (uint64_t)std::llround(sr_ * 1.5)) return;
        const uint64_t oldest = tw - av;

        uint64_t dummyS = 0, dummyE = 0, vS = 0, vE = 0;
        resolveTapeViewAndGrab(tw, av, dummyS, dummyE, vS, vE);
        if (vE <= vS + 2048) return;

        float sN = mpc::clamp(getNormalised(pPracLoopStart_), 0.0f, 0.985f);
        float eN = mpc::clamp(getNormalised(pPracLoopEnd_),   0.015f, 1.0f);
        if (eN < sN + 0.015f) eN = std::min(1.0f, sN + 0.015f);

        const double vSpan = (double)(vE - vS);
        uint64_t rawS = vS + (uint64_t)std::llround((double)sN * vSpan);
        uint64_t rawE = vS + (uint64_t)std::llround((double)eN * vSpan);
        if (rawE <= rawS + 2048) return;

        const double curBpm = mpc::clamp((double)get(pGrabBpm_), 50.0, 200.0);
        const bool autoBpm = (getInt(pBpmMode_) == 0);
        const bool keepLen = pracPanKeepLen_.exchange(false, std::memory_order_acq_rel);
        auto snap = bts::snapPracticeLoopWingsToBeats(
            historyBuf_.data(), historyCapFrames_,
            rawS, rawE, oldest, tw, curBpm, sr_, autoBpm);
        // When panning the whole window, preserve exact musical beat count cleanly!
        if (keepLen && snap.bpm >= 50.0 && snap.bpm <= 200.0)
        {
            const double beatF = (60.0 / snap.bpm) * sr_;
            const int wantBeats = std::max(1, (int)std::lround((double)(rawE - rawS) / std::max(1.0, beatF)));
            uint64_t endCand = snap.startAbs + (uint64_t)std::llround((double)wantBeats * beatF);
            if (endCand <= tw && endCand > snap.startAbs + 2048)
            {
                snap.endAbs = endCand;
                snap.beats = wantBeats;
            }
        }

        if (snap.endAbs > snap.startAbs + 2048)
        {
            pracAlignedStart_.store(snap.startAbs, std::memory_order_release);
            pracAlignedEnd_.store(snap.endAbs, std::memory_order_release);
            pracAlignedBpm_.store(snap.bpm, std::memory_order_relaxed);
            if (autoBpm && snap.bpm >= 50.0 && snap.bpm <= 200.0 && std::fabs(snap.bpm - curBpm) >= 0.2)
            {
                set(pGrabBpm_, (float)snap.bpm);
                notifyHostParameterChanged(pGrabBpm_);
            }
            syncPracWingParamsFromAbs(snap.startAbs, snap.endAbs, true);
            pracInfoDirty_.store(true, std::memory_order_release);
        }
    }

    void nudgePracticeLoopByBars(int deltaBars)
    {
        if (historyCapFrames_ == 0 || deltaBars == 0) return;
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
        if (av < 4410) return;
        const uint64_t oldest = tw - av;

        uint64_t sA = 0, eA = 0, vS = 0, vE = 0;
        const double bpm = resolveActivePracticeLoop(tw, av, sA, eA, vS, vE);
        if (eA <= sA + 2048) return;

        const uint64_t barFrames = (uint64_t)std::llround((240.0 / std::max(30.0, bpm)) * sr_);
        const uint64_t span = eA - sA;
        const int64_t shift = (int64_t)deltaBars * (int64_t)barFrames;

        int64_t newS = (int64_t)sA + shift;
        if (newS < (int64_t)oldest) newS = (int64_t)oldest;
        if (newS + (int64_t)span > (int64_t)tw)
            newS = std::max<int64_t>((int64_t)oldest, (int64_t)tw - (int64_t)span);
        const uint64_t uS = (uint64_t)newS;
        const uint64_t uE = std::min<uint64_t>(tw, uS + span);
        if (uE <= uS + 2048) return;

        pracBmLoopStart_.store(0, std::memory_order_release);
        pracBmLoopEnd_.store(0, std::memory_order_release);
        pracWingCustom_.store(true, std::memory_order_release);
        pracAlignedStart_.store(uS, std::memory_order_release);
        pracAlignedEnd_.store(uE, std::memory_order_release);
        ensureRangeVisibleInZoomedView(uS, uE);
        syncPracWingParamsFromAbs(uS, uE, true);
        pracAlignedBpm_.store(bpm, std::memory_order_relaxed);
        pracInfoDirty_.store(true, std::memory_order_release);

        char msg[32];
        std::snprintf(msg, sizeof(msg), "LOOP %+d BAR%s", deltaBars, (std::abs(deltaBars) == 1) ? "" : "S");
        flashStatus(msg, 1200);
    }

    void processKnobResets(uint32_t mask)
    {
        struct KnobResetSpec { int targetParam; float defPlain; const char* toast; };
        const KnobResetSpec specs[kNumKnobResets] = {
            { pMaster_,       0.0f,   "RESET: MASTER -> 0.0 dB" },
            { pBass_,         0.0f,   "RESET: BASS -> 0.0 dB" },
            { pMid_,          0.0f,   "RESET: MID -> 0.0 dB" },
            { pTreble_,       0.0f,   "RESET: TREBLE -> 0.0 dB" },
            { pTapePos_,      1.0f,   "RESET: TAPE POS -> LIVE" },
            { pGrabBpm_,      120.0f, "RESET: BPM -> 120.0" },
            { pSense_,        50.0f,  "RESET: SENSE -> 50%" },
            { pGridShift_,    0.0f,   "RESET: GRID SHIFT -> 0%" },
            { pSlPitch_,      0.0f,   "RESET: SLICE PITCH -> 0 st" },
            { pSlLevel_,      0.0f,   "RESET: SLICE LEVEL -> 0 dB" },
            { pPracFocus_,    0.0f,   "RESET: STEM -> FULL" },
            { pPracSpeed_,    100.0f, "RESET: SPEED -> 100%" },
            { pPracPitch_,    0.0f,   "RESET: PITCH -> 0 st" },
            { pPracFine_,     0.0f,   "RESET: FINE TUNE -> 0 ct" },
            { pPracFocusAmt_, 75.0f,  "RESET: FOCUS AMT -> 75%" },
            { pPracClickLvl_, -6.0f,  "RESET: CLICK LVL -> -6 dB" },
        };

        const char* lastToast = nullptr;
        for (int k = 0; k < kNumKnobResets; ++k)
        {
            if ((mask & (1u << (uint32_t)k)) == 0) continue;
            const auto& sp = specs[k];
            set(sp.targetParam, sp.defPlain);
            notifyHostParameterChanged(sp.targetParam);
            lastToast = sp.toast;

            if (sp.targetParam == pTapePos_)
            {
                pracWingCustom_.store(false, std::memory_order_release);
                jumpLiveReq_.post();
            }
            else if (sp.targetParam == pGrabBpm_)
            {
                pracWingCustom_.store(false, std::memory_order_release);
                tapeGrabStartDirty_.store(true, std::memory_order_release);
                headerInfoDirty_.store(true, std::memory_order_release);
            }
            else if (sp.targetParam == pGridShift_)
            {
                gridShiftSyncReq_.post();
            }
            else if (sp.targetParam == pSlPitch_)
            {
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                sliceEdits_[(size_t)idx].pitchSemis.store(0.0f, std::memory_order_relaxed);
                sliceInfoDirty_.store(true, std::memory_order_release);
            }
            else if (sp.targetParam == pSlLevel_)
            {
                int idx = mpc::clamp(getInt(pEditSlice_) - 1, 0, kMaxSlices - 1);
                sliceEdits_[(size_t)idx].levelDb.store(0.0f, std::memory_order_relaxed);
            }
            else if (sp.targetParam == pPracSpeed_)
            {
                pracManualSpeedReq_.store(100.0f, std::memory_order_release);
                pracInfoDirty_.store(true, std::memory_order_release);
            }
            else if (sp.targetParam == pPracPitch_ || sp.targetParam == pPracFine_)
            {
                pracInfoDirty_.store(true, std::memory_order_release);
            }
            else if (sp.targetParam == pPracFocus_ || sp.targetParam == pPracFocusAmt_)
            {
                pracInfoDirty_.store(true, std::memory_order_release);
            }
        }
        if (lastToast)
            flashStatus(lastToast, 1300);
    }

    void processSampleKnobResets(uint32_t mask)
    {
        struct SampleResetSpec { int targetParam; float defPlain; const char* toast; };
        const SampleResetSpec specs[kNumSampleResets] = {
            { pPitch_,         0.0f,     "RESET: PITCH -> 0.0 st" },
            { pFine_,          0.0f,     "RESET: FINE -> 0 ct" },
            { pSampleStemAmt_, 100.0f,   "RESET: STEM AMT -> 100%" },
            { pCutoff_,        20000.0f, "RESET: CUTOFF -> 20 kHz" },
            { pReso_,          0.0f,     "RESET: RESO -> 0%" },
            { pDrive_,         0.0f,     "RESET: DRIVE -> 0%" },
            { pLofi_,          0.0f,     "RESET: LO-FI -> 0%" },
            { pAttack_,        1.0f,     "RESET: ATTACK -> 1 ms" },
            { pDecay_,         4000.0f,  "RESET: DECAY -> 4000 ms" },
            { pSustain_,       100.0f,   "RESET: SUSTAIN -> 100%" },
            { pRelease_,       20.0f,    "RESET: RELEASE -> 20 ms" },
        };
        const char* lastToast = nullptr;
        for (int k = 0; k < kNumSampleResets; ++k)
        {
            if ((mask & (1u << (uint32_t)k)) == 0) continue;
            const auto& sp = specs[k];
            set(sp.targetParam, sp.defPlain);
            notifyHostParameterChanged(sp.targetParam);
            lastToast = sp.toast;
            if (sp.targetParam == pSampleStemAmt_)
                stemBankDirty_.store(true, std::memory_order_release);
        }
        if (lastToast)
            flashStatus(lastToast, 1300);
    }

    void processChoiceSteps()
    {
        const int targets[kNumChoiceStepTargets] = { pSampleStem_, pPracFocus_, pPracPads_, pExportPath_ };
        for (int slot = 0; slot < kNumChoiceStepTargets; ++slot)
        {
            const int delta = choiceStepDelta_[slot].exchange(0, std::memory_order_acq_rel);
            if (delta == 0) continue;
            const int target = targets[slot];
            const int count = (int)params_[(size_t)target].choices.size();
            if (count <= 1) continue;
            const int cur = getInt(target);
            const int next = ((cur + delta) % count + count) % count;
            set(target, (float)next);
            notifyHostParameterChanged(target);
            if (target == pSampleStem_)
            {
                stemBankDirty_.store(true, std::memory_order_release);
                headerInfoDirty_.store(true, std::memory_order_release);
                exportInfoDirty_.store(true, std::memory_order_release);
            }
            else if (target == pPracFocus_ || target == pPracPads_)
            {
                pracInfoDirty_.store(true, std::memory_order_release);
            }
            else if (target == pExportPath_)
            {
                exportInfoDirty_.store(true, std::memory_order_release);
            }
        }
    }

    void handlePracticeBookmarkTap(int slot)
    {
        slot = mpc::clamp(slot, 0, 3);
        const bool isSetMode = bookmarkArmed_.load(std::memory_order_acquire);
        if (isSetMode)
        {
            uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
            uint64_t av = std::min<uint64_t>(tw, (uint64_t)historyCapFrames_);
            uint64_t sA = 0, eA = 0, vS = 0, vE = 0;
            const double bpm = resolveActivePracticeLoop(tw, av, sA, eA, vS, vE);
            if (av >= 4410 && eA > sA + 2048)
            {
                {
                    std::lock_guard<std::mutex> lk(pracMu_);
                    bmBank_.store(slot, sA, eA, getInt(pGrabBars_), (float)bpm,
                                  get(pPracSpeed_), (float)getInt(pPracPitch_));
                }
                pracBmLoopStart_.store(sA, std::memory_order_release);
                pracBmLoopEnd_.store(eA, std::memory_order_release);
                syncPracWingParamsFromAbs(sA, eA, true);
                pracAlignedBpm_.store(bpm, std::memory_order_relaxed);
                char msg[32];
                std::snprintf(msg, sizeof(msg), "SAVED BOOKMARK %c", 'A' + slot);
                flashStatus(msg, 1800);
            }
            else
            {
                flashStatus("NO AUDIO TO BOOKMARK", 1600);
            }
            syncingPracParams_.store(true, std::memory_order_release);
            set(pPracBmSet_, 0.0f);
            notifyHostParameterChanged(pPracBmSet_);
            syncingPracParams_.store(false, std::memory_order_release);
            updateBookmarkStateParams(true);
            pracInfoDirty_.store(true, std::memory_order_release);
            return;
        }

        // Jump to saved Bookmark slot (Beat-1 quantized if Practice Loop is already running!)
        bool hasSlot = false;
        mpc::dsp::PracticeBookmark bmCopy{};
        {
            std::lock_guard<std::mutex> lk(pracMu_);
            hasSlot = bmBank_.hasValid(slot);
            if (hasSlot)
            {
                bmBank_.requestJump(slot, getBool(pPracLoop_));
                bmCopy = bmBank_.slot(slot);
            }
        }
        if (!hasSlot)
        {
            char msg[32];
            std::snprintf(msg, sizeof(msg), "BM %c EMPTY · TAP SET", 'A' + slot);
            flashStatus(msg, 1600);
            return;
        }
        if (!getBool(pPracLoop_))
        {
            pracBmLoopStart_.store(bmCopy.startAbs, std::memory_order_release);
            pracBmLoopEnd_.store(bmCopy.endAbs, std::memory_order_release);
            ensureRangeVisibleInZoomedView(bmCopy.startAbs, bmCopy.endAbs);
            syncPracWingParamsFromAbs(bmCopy.startAbs, bmCopy.endAbs, true);
            pracAlignedBpm_.store(bmCopy.bpm, std::memory_order_relaxed);
            char msg[32];
            std::snprintf(msg, sizeof(msg), "JUMPED -> BM %c", 'A' + slot);
            flashStatus(msg, 1500);
        }
        else
        {
            char msg[32];
            std::snprintf(msg, sizeof(msg), "QUEUED BM %c (BEAT 1)", 'A' + slot);
            flashStatus(msg, 1400);
        }
        updateBookmarkStateParams(true);
        pracInfoDirty_.store(true, std::memory_order_release);
    }

    void handlePracticeRemoteCommand(mpc::dsp::PracticeRemoteCmd cmd)
    {
        using Cmd = mpc::dsp::PracticeRemoteCmd;
        syncingPracParams_.store(true, std::memory_order_release);
        switch (cmd)
        {
            case Cmd::ToggleLoop:
            {
                bool next = !getBool(pPracLoop_);
                if (next && getBool(pTapePlay_))
                {
                    set(pTapePlay_, 0.0f);
                    notifyHostParameterChanged(pTapePlay_);
                }
                set(pPracLoop_, next ? 1.0f : 0.0f);
                notifyHostParameterChanged(pPracLoop_);
                if (next) pracRestartReq_.store(true, std::memory_order_release);
                flashStatus(next ? "PRACTICE LOOP ON" : "PRACTICE LOOP OFF", 1200);
                break;
            }
            case Cmd::RestartWithCountIn:
                if (getBool(pTapePlay_))
                {
                    set(pTapePlay_, 0.0f);
                    notifyHostParameterChanged(pTapePlay_);
                }
                set(pPracLoop_, 1.0f);
                notifyHostParameterChanged(pPracLoop_);
                pracRestartReq_.store(true, std::memory_order_release);
                flashStatus("COUNT-IN RESTART", 1200);
                break;
            case Cmd::JumpBookmarkA:
            case Cmd::JumpBookmarkB:
            case Cmd::JumpBookmarkC:
            case Cmd::JumpBookmarkD:
                syncingPracParams_.store(false, std::memory_order_release);
                handlePracticeBookmarkTap((int)cmd - (int)Cmd::JumpBookmarkA);
                return;
            case Cmd::ResetStepUp:
            {
                float s0 = stepUp_.resetToStart();
                set(pPracSpeed_, s0);
                notifyHostParameterChanged(pPracSpeed_);
                pracManualSpeedReq_.store(s0, std::memory_order_release);
                flashStatus("STEP-UP RESET", 1200);
                break;
            }
            case Cmd::SpeedDown5:
            case Cmd::SpeedUp5:
            {
                float next = mpc::clamp(get(pPracSpeed_) + (cmd == Cmd::SpeedUp5 ? 5.0f : -5.0f), 50.0f, 130.0f);
                set(pPracSpeed_, next);
                notifyHostParameterChanged(pPracSpeed_);
                pracManualSpeedReq_.store(next, std::memory_order_release);
                char msg[24];
                std::snprintf(msg, sizeof(msg), "SPEED %d%%", (int)std::lround(next));
                flashStatus(msg, 1200);
                break;
            }
            case Cmd::CycleStemFocus:
            {
                int next = (getInt(pPracFocus_) + 1) % 8;
                set(pPracFocus_, (float)next);
                notifyHostParameterChanged(pPracFocus_);
                break;
            }
            case Cmd::ToggleGapDrop:
            {
                int next = (getInt(pPracGap_) == 0) ? 1 : 0;
                set(pPracGap_, (float)next);
                notifyHostParameterChanged(pPracGap_);
                break;
            }
            case Cmd::ToggleClick:
            {
                int next = (getInt(pPracClick_) == 0) ? 2 : 0;
                set(pPracClick_, (float)next);
                notifyHostParameterChanged(pPracClick_);
                break;
            }
            case Cmd::ToggleDrone:
            {
                int next = (getInt(pPracDrone_) + 1) % 3;
                set(pPracDrone_, (float)next);
                notifyHostParameterChanged(pPracDrone_);
                break;
            }
            case Cmd::NudgeBack1Bar:
                syncingPracParams_.store(false, std::memory_order_release);
                nudgePracticeLoopByBars(-1);
                return;
            case Cmd::NudgeFwd1Bar:
                syncingPracParams_.store(false, std::memory_order_release);
                nudgePracticeLoopByBars(+1);
                return;
            case Cmd::SetStemFull:
            case Cmd::SetStemNoVocal:
            case Cmd::SetStemVocals:
            case Cmd::SetStemNoBass:
            case Cmd::SetStemBassSolo:
            case Cmd::SetStemBassOctave:
            case Cmd::SetStemDrumsOnly:
            case Cmd::SetStemNoDrums:
            {
                const int stemIdx = (int)cmd - (int)Cmd::SetStemFull;
                set(pPracFocus_, (float)stemIdx);
                notifyHostParameterChanged(pPracFocus_);
                static constexpr const char* kStemNames[8] = {
                    "FULL MIX", "NO VOCALS", "VOCALS", "NO BASS", "BASS+", "BASS+8V", "DRUMS", "NO DRUMS"
                };
                char msg[32];
                std::snprintf(msg, sizeof(msg), "PRAC STEM: %s", kStemNames[mpc::clamp(stemIdx, 0, 7)]);
                flashStatus(msg, 1200);
                break;
            }
            default: break;
        }
        syncingPracParams_.store(false, std::memory_order_release);
        pracInfoDirty_.store(true, std::memory_order_release);
    }

    std::string formatPracticeHeaderText() const
    {
        const int pitchSt = getInt(pPracPitch_);
        const int spd = (int)std::lround(get(pPracSpeed_));
        const int tgt = (int)std::lround(get(pPracStepTgt_));
        const bool stepOn = (getInt(pPracStepMode_) > 0);
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        uint64_t s = 0, e = 0;
        const double srcBpm = selectPracticeRange(tw, std::min<uint64_t>(tw, historyCapFrames_), s, e);
        const double effBpm = srcBpm * ((double)spd * 0.01);
        char buf[64];
        if (stepOn)
            std::snprintf(buf, sizeof(buf), "%.1f BPM · %d%%->%d%%", effBpm, spd, tgt);
        else if (spd != 100)
            std::snprintf(buf, sizeof(buf), "%.1f BPM (%.1f) · %d%%", effBpm, srcBpm, spd);
        else if (pitchSt != 0)
            std::snprintf(buf, sizeof(buf), "%.1f BPM · 100%% · %+dst", srcBpm, pitchSt);
        else
            std::snprintf(buf, sizeof(buf), "%.1f BPM · 100%%", srcBpm);
        return std::string(buf).substr(0, 28);
    }

    int practiceBeatCount() const
    {
        const uint64_t tw = historyTotalWritten_.load(std::memory_order_acquire);
        const uint64_t av = std::min<uint64_t>(tw, historyCapFrames_);
        if (av < 4410 || sr_ <= 0) return 0;
        uint64_t s = 0, e = 0, vS = 0, vE = 0;
        const double bpm = resolveActivePracticeLoop(tw, av, s, e, vS, vE);
        // Duration and source tempo scale inversely under time stretch.
        return e > s ? (int)std::lround((double)(e - s) * bpm / (60.0 * sr_)) : 0;
    }

    std::string formatPracticeLengthText() const
    {
        const int beats = practiceBeatCount();
        if (beats == 0) return "--";
        const bool bars = (beats % 4) == 0;
        const int n = bars ? beats / 4 : beats;
        return std::to_string(n) + (bars ? " BAR" : " BEAT") + (n == 1 ? "" : "S");
    }

    std::string formatPracticeStepInfoText() const
    {
        const int stepM = getInt(pPracStepMode_);
        if (stepM > 0)
        {
            const int cur = (int)std::lround(pracActiveSpeedPct_.load(std::memory_order_relaxed));
            const int tgt = (int)std::lround(get(pPracStepTgt_));
            const int rep = stepUp_.repsAtCurrent() + 1;
            const int evN = stepUp_.everyN();
            char buf[40];
            std::snprintf(buf, sizeof(buf), "STEP %d%%->%d%% · REP %d/%d", cur, tgt, rep, evN);
            return std::string(buf).substr(0, 31);
        }
        return "SET LOOP OR TAP PRACTICE";
    }

    std::string formatPracticePocketText() const
    {
        if (padPocket_.hitCount() == 0)
            return (getInt(pPracPads_) == 1) ? "PADS: A01-A12 REMOTE" : "TAP PADS TO GRADE POCKET";
        const int pct = (int)std::lround(padPocket_.pocketScorePct());
        const int ms  = (int)std::lround(padPocket_.lastErrorMs());
        char buf[36];
        std::snprintf(buf, sizeof(buf), "POCKET %d%% · %+dms", pct, ms);
        return std::string(buf).substr(0, 31);
    }

    // -----------------------------------------------------------------------
    // Voice triggering & Speaker EQ helpers (audio thread)
    // -----------------------------------------------------------------------
    void updateSpeakerEq(float bassDb, float midDb, float trebleDb, bool force)
    {
        if (force || std::fabs(bassDb - lastBassDb_) > 0.05f)
        {
            lastBassDb_ = bassDb;
            bassEq_.setCoeffs(mpc::dsp::BiquadCoeffs::lowShelf(sr_, 110.0f, 0.707f, bassDb));
        }
        if (force || std::fabs(midDb - lastMidDb_) > 0.05f)
        {
            lastMidDb_ = midDb;
            midEq_.setCoeffs(mpc::dsp::BiquadCoeffs::peak(sr_, 1000.0f, 0.85f, midDb));
        }
        if (force || std::fabs(trebleDb - lastTrebleDb_) > 0.05f)
        {
            lastTrebleDb_ = trebleDb;
            trebleEq_.setCoeffs(mpc::dsp::BiquadCoeffs::highShelf(sr_, 6000.0f, 0.707f, trebleDb));
        }
    }

    void triggerNote(int note, int vel, int bankIdx, const SampleBank& bank, const SliceTable& st,
                     int sliceMode, int playMode, int monMode, float startTrim, float endTrim, bool reverse,
                     float atkMs, float decMs, float sus01, float relMs, float cutoffHz,
                     float reso1, float reso2, float reso3)
    {
        if (bank.numFrames < 64 || st.count <= 0) return;

        // In Auto monitor mode (monMode == 1), hitting a pad mutes BT immediately and pauses phone playback!
        if (monMode == 1)
        {
            padMuteHold_ = (int)(4.0 * sr_);
            if (btSink_.isStreaming())
                autoPausePending_.store(true, std::memory_order_release);
        }

        // In Choke mode, smoothly choke all currently playing voices
        if (playMode == 0)
        {
            for (auto& v : voices_)
            {
                if (v.active) { v.choking = true; v.stutterActive = false; v.noteHeld = false; }
            }
        }

        // Pick a free voice, else oldest choking voice, else oldest active voice
        int chosen = -1;
        for (int i = 0; i < kMaxVoices; ++i)
            if (!voices_[i].active) { chosen = i; break; }
        if (chosen < 0)
        {
            uint32_t oldestAge = 0;
            for (int i = 0; i < kMaxVoices; ++i)
            {
                if (voices_[i].ageSamples >= oldestAge)
                {
                    oldestAge = voices_[i].ageSamples;
                    chosen = i;
                }
            }
        }
        if (chosen < 0) chosen = 0;

        // Determine which slice and pitch ratio
        int sliceIdx = 0;
        double noteRatio = (double)bank.sampleRate / sr_;
        if (sliceMode == 2) // Keys mode: play last selected slice chromatically centered on C3 (60)
        {
            sliceIdx = mpc::clamp(lastTriggeredSlice_, 0, st.count - 1);
            noteRatio *= std::pow(2.0, (double)(note - 60) / 12.0);
        }
        else // Grid / Auto: Chromatic C1 (MIDI 36 = Pad A01 = Slice 0)
        {
            int padIdx = note - kBaseMidiNote;
            while (padIdx < 0) padIdx += st.count;
            padIdx = padIdx % st.count;
            sliceIdx = st.padMap[(size_t)padIdx];
            lastTriggeredSlice_ = sliceIdx;
            padSelectedSlice_.store(sliceIdx, std::memory_order_release);
        }

        uint32_t sFrame = 0, eFrame = 0;
        resolveSliceBounds(sliceIdx, bank, st, startTrim, endTrim, sFrame, eFrame);
        if (eFrame <= sFrame + 16) return;

        const AtomicSliceEdit& ed = sliceEdits_[(size_t)mpc::clamp(sliceIdx, 0, kMaxSlices - 1)];
        const float slPitch = ed.pitchSemis.load(std::memory_order_relaxed);
        const float slGain  = dbToLin(ed.levelDb.load(std::memory_order_relaxed));
        const bool  slRev   = reverse ^ ed.reverse.load(std::memory_order_relaxed);
        const bool  slLoop  = ed.loop.load(std::memory_order_relaxed);

        SamplerVoice& v = voices_[chosen];
        v.reset();
        v.active = true;
        v.choking = false;
        v.midiNote = note;
        v.bankIdx = bankIdx;
        v.sliceStart = sFrame;
        v.sliceEnd = eFrame;
        v.reverse = slRev;
        v.loopSlice = slLoop;
        v.playPos = slRev ? (double)eFrame : (double)sFrame;
        v.baseRatio = noteRatio * std::pow(2.0, (double)slPitch / 12.0);
        v.velocity = 0.25f + 0.75f * ((float)vel / 127.0f);
        v.sliceGain = slGain;
        v.gateMode = (playMode == 2);
        v.noteHeld = true;
        v.tapeSpeed = 1.0f;

        v.env.set(atkMs, decMs, sus01, relMs);
        v.env.noteOn();
        v.fltL1.set(cutoffHz, reso1); v.fltR1.set(cutoffHz, reso1);
        v.fltL2.set(cutoffHz, reso2); v.fltR2.set(cutoffHz, reso2);
        v.fltL3.set(cutoffHz, reso3); v.fltR3.set(cutoffHz, reso3);
    }

    void releaseNote(int note, int playMode)
    {
        for (auto& v : voices_)
        {
            if (v.active && v.midiNote == note)
            {
                v.noteHeld = false;
                // Stop stutter cleanly on pad release, or stop voice on release in Gate mode
                if (playMode == 2 || v.stutterActive)
                {
                    v.stutterActive = false;
                    v.env.noteOff();
                }
            }
        }
    }

    // Parameter indices
    int pMaster_ = 0, pBtLevel_ = 1, pBass_ = 2, pTreble_ = 3;
    int pBtActive_ = 4, pPairMode_ = 5, pBtPlay_ = 6, pBtNext_ = 7;
    int pPadLevel_ = 8, pBtStatus_ = 9, pHistInfo_ = 10, pMonMode_ = 11;
    int pGrabBars_ = 12, pLookback_ = 13, pGrabNow_ = 14, pExportKit_ = 15;
    int pSliceMode_ = 16, pSlices_ = 17, pSense_ = 18, pFlipPads_ = 19;
    int pPlayMode_ = 20, pStartTrim_ = 21, pEndTrim_ = 22, pReverse_ = 23;
    static constexpr int kWaveBars = 96;
    static constexpr int kTapeBars = 64;
    static constexpr int kChopMarkers = 31;
    int pPitch_ = 24, pFine_ = 25, pCutoff_ = 26, pReso_ = 27;
    int pAttack_ = 28, pDecay_ = 29, pSustain_ = 30, pRelease_ = 31;
    int pDrive_ = 32, pLofi_ = 33, pTapeStop_ = 34, pStutter_ = 35;
    int pWave_[kWaveBars]{};
    int pGrabBpm_ = 68, pBpmMode_ = 69, pTapTempo_ = 70;
    int pEditSlice_ = 71, pSlStart_ = 72, pSlEnd_ = 73, pSlPitch_ = 74, pSlLevel_ = 75;
    int pSlRev_ = 76, pSlLoop_ = 77, pGridShift_ = 78, pNormalize_ = 79;
    int pRecBuf_ = 112, pExportDest_ = 113, pTapePlay_ = 114, pTapePos_ = 115;
    int pTapeWave_[kTapeBars]{};
    int pExportMode_ = 180;
    int pChop_[kChopMarkers]{};
    int pTapeGrabStart_ = 244;
    int pBtPrev_ = 245;
    int pTapeGrabEnd_ = 246;
    int pPulse_[kNumPulses]{};
    int pToastActive_ = 255;
    int pJumpLive_ = 256;
    int pPurgeBuf_ = 258;
    int pHeaderInfo_ = 260;
    int pBtArtist_ = 261;
    int pExportTarget_ = 262, pPadAudioMode_ = 263, pTargetPad_ = 264, pExportChoke_ = 265;
    int pNewKitBtn_ = 266, pExportPreview_ = 268, pExportKitInfo_ = 269;
    int pBtState_ = 270, pBtMeterL_ = 271, pBtMeterR_ = 272, pBtPhoneVol_ = 273;
    int pHistFill_ = 274, pHistRecDot_ = 275, pTapeZoom_ = 276, pSliceZoom_ = 277;
    int pZoomSlStart_ = 278, pZoomSlEnd_ = 279, pPlaySlice_ = 280;
    int pExportBank_ = 282, pExportBankPad_ = 283;
    int pPadCell_[16]{};
    int pUndoPad_ = 300, pExportFolder_ = 302, pExportDrive_ = 303;
    int pSliceInfo_ = 304, pTapeWinInfo_ = 305, pKitCountInfo_ = 306, pTapeAudCursor_ = 307, pMid_ = 308;
    // Practice Studio parameters (309..335)
    int pPracSpeed_ = 309, pPracPitch_ = 310, pPracFine_ = 311, pPracFocus_ = 312, pPracFocusAmt_ = 313;
    int pPracGap_ = 314, pPracClick_ = 315, pPracClickLvl_ = 316, pPracStepMode_ = 317, pPracStepEvery_ = 318;
    int pPracStepTgt_ = 319, pPracLoop_ = 320, pPracCountIn_ = 321, pPracDrone_ = 322, pPracPads_ = 323;
    int pPracBmSlot_ = 324, pPracBmSet_ = 325;
    int pPracBmState_[4]{};
    int pPracPocketPos_ = 330, pPracPocketTxt_ = 331, pPracHeader_ = 332, pPracLength_ = 333, pPracStepInfo_ = 334;
    int pPrintPractice_ = 335;
    int pExportPath_ = 336, pExportCfmShow_ = 337, pExportCfmWhat_ = 338, pExportCfmPath_ = 339;
    int pPracLoopStart_ = 340, pPracLoopEnd_ = 341;
    static constexpr int kNumKnobResets = 16;
    int pKnobReset_[kNumKnobResets]{};
    std::array<std::atomic<bool>, kNumKnobResets> prevKnobReset_{};
    std::atomic<uint32_t> knobResetMask_{0};
    int pPracNudgeBack_ = 358, pPracNudgeFwd_ = 359, pPracRestartBtn_ = 360, pPracStepRun_ = 361;
    int pPracLoopPan_ = 362;
    int pTapeViewBack_ = 363, pTapeViewFwd_ = 364;
    int pSampleStem_ = 365, pSampleStemAmt_ = 366, pPracExportLoop_ = 367;
    static constexpr int kNumSampleResets = 11;
    int pSampleReset_[kNumSampleResets]{};
    int pSampleInfo_ = 379;
    int pSampleRow0On_ = 380, pSampleRow1On_ = 381, pSampleRow2On_ = 382;
    int pSamplePlay_ = 383, pSampleCursor_ = 384;
    static constexpr int kNumChoiceStepTargets = 4;
    static constexpr int kNumChoiceSteps = kNumChoiceStepTargets * 2;
    int pChoiceStep_[kNumChoiceSteps]{};
    std::array<std::atomic<bool>, kNumChoiceSteps> prevChoiceStep_{};
    std::array<std::atomic<int>, kNumChoiceStepTargets> choiceStepDelta_{};
    std::atomic<bool> samplePlayRestart_{false}, stopSamplePlayNotifyReq_{false};
    std::atomic<float> sampleCursorNorm_{0.0f};
    bool prevSamplePlayAudio_ = false;
    std::array<std::atomic<bool>, kNumSampleResets> prevSampleReset_{};
    std::atomic<uint32_t> sampleResetMask_{0};
    std::atomic<bool> prevPracExportLoop_{false};
    std::atomic<bool> pracExportLoopReq_{false};
    std::atomic<bool> prevPracNudgeBack_{false}, prevPracNudgeFwd_{false}, prevPracRestartBtn_{false}, prevPracStepRun_{false};
    std::atomic<bool> prevTapeViewBack_{false}, prevTapeViewFwd_{false};
    std::atomic<int> pracNudgeReq_{0}, tapeViewPanReq_{0};
    std::atomic<bool> pracPlayEnsureReq_{false}, pracStepRunReq_{false};
    std::atomic<bool> pracPanUiDirty_{false}, pracPanKeepLen_{false};

    // Bluetooth A2DP sink worker
    bts::BluetoothA2dpSink btSink_;
    std::atomic<bool> prevPairMode_{false};

    // 10-minute (or 4-min on 32-bit ARM) stereo 16-bit rolling history buffer
    std::vector<int16_t> historyBuf_;
    size_t historyCapFrames_ = 0;
    std::atomic<uint64_t> historyTotalWritten_{0};

    // Double-buffered sample banks & slice tables + untouched cleanBank_ for non-destructive Stem Focus
    SampleBank banks_[2];
    SampleBank cleanBank_;
    SliceTable slices_[2];
    std::array<AtomicSliceEdit, kMaxSlices> sliceEdits_{};
    std::atomic<int> activeBank_{0};
    std::atomic<int> audioSafeBank_{0};
    std::atomic<int> activeSlice_{0};
    int lastAudioBank_ = 0;
    int lastTriggeredSlice_ = 0;

    // State-load staging
    std::mutex stageMu_;
    SampleBank stagedBank_;
    SliceTable stagedSlices_;
    bool stagedHasAudio_ = false;
    std::atomic<bool> stagedBankPending_{false};
    std::atomic<int> playingControl_{-1};
    std::atomic<bool> staleConfirmation_{false};
    std::atomic<int64_t> sessionRefreshAt_{0};
    std::atomic<bool> bookmarkArmed_{false}, sessionDisplayDirty_{false};

    // Background sample/export worker
    std::thread sampleWorker_;
    std::atomic<bool> sampleWorkerRunning_{false};
    std::atomic<bool> sampleWorkerStop_{false};
    const int64_t ctorMs_ = nowMs();
    // Collapse rapid edits into a single worker job. A project change can
    // cancel the entire pending batch before it touches the newly loaded bank.
    struct WorkerRequest
    {
        std::atomic<int64_t> due{0};
        void post() { due.store(nowMs() + 40, std::memory_order_release); }
        void cancel() { due.store(0, std::memory_order_release); }
        bool take(int64_t now)
        {
            auto at = due.load(std::memory_order_acquire);
            return at && now >= at && due.compare_exchange_strong(at, 0, std::memory_order_acq_rel);
        }
    };
    WorkerRequest grabReq_, resliceReq_, flipReq_, jumpLiveReq_, purgeReq_, newKitReq_;
    std::atomic<bool> purgeInProgress_{false};
    std::atomic<uint32_t> grabGeneration_{1};
    std::atomic<bool> exportArmed_{false};
    std::atomic<int64_t> exportOnSinceMs_{0};
    std::atomic<bool> flipActive_{false};
    std::atomic<bool> syncingSliceParams_{false};
    std::atomic<float> lastSyncedSlStart_{-1.0f};
    std::atomic<float> lastSyncedSlEnd_{-1.0f};
    std::atomic<int64_t> lastSyncSliceMs_{0};
    std::atomic<bool> syncingTapePos_{false};
    std::atomic<bool> syncingTapeWindow_{false};
    std::atomic<bool> syncingPracWings_{false};
    std::atomic<bool> pracWingCustom_{false};
    std::atomic<bool> pracWingSnapReq_{false};
    std::atomic<bool> syncingExportPad_{false};
    std::atomic<int64_t> lastUserTouchMs_{0};
    std::atomic<uint64_t> tapeViewStartAbs_{0};
    std::atomic<uint64_t> tapeViewEndAbs_{0};
    std::atomic<bool> tapeAudRestart_{false};
    std::atomic<float> tapeAudCursorNorm_{0.0f};
    std::atomic<float> btPeakL_{0.0f};
    std::atomic<float> btPeakR_{0.0f};
    std::atomic<bool> clearPadMuteHold_{false};
    std::atomic<bool> playSliceReq_{false};
    WorkerRequest tapeZoomReq_, undoPadReq_;
    std::atomic<bool> sliceZoomDirty_{false};
    std::atomic<bool> zoomEditSyncDirty_{false};
    std::atomic<bool> sliceInfoDirty_{false};
    std::atomic<bool> padCellsDirty_{false};
    std::atomic<uint32_t> sliceZoomStartFrame_{0};
    std::atomic<uint32_t> sliceZoomEndFrame_{0};
    std::atomic<int> targetPadSyncReq_{-1};
    std::atomic<int> exportBankReq_{-1};
    std::atomic<int> exportBankPadReq_{-1};
    double tapeAuditionAbs_ = 0.0;
    bool prevAuditionAudio_ = false;
    std::atomic<int>  padSelectedSlice_{-1};
    std::atomic<int>  editSliceReq_{-1};
    WorkerRequest gridShiftSyncReq_, normalizeReq_;
    std::atomic<bool> prevNormalize_{false};
    std::atomic<bool> waveUpdatePending_{false};
    std::atomic<bool> chopMarkersDirty_{false};
    std::atomic<bool> tapeGrabStartDirty_{false};
    std::atomic<bool> headerInfoDirty_{false};
    std::atomic<bool> exportInfoDirty_{false};
    std::atomic<bool> autoPausePending_{false};
    std::atomic<bool> isRecordingHistory_{false};
    std::atomic<float> pendingTapBpm_{0.0f};
    mpc::dsp::StreamingTempoTracker liveTempoTracker_;
    uint32_t flipSeed_ = 0x51C3CAFEu;

    // Timed action button pulse halos (lock-free atomic timestamps)
    std::array<std::atomic<int64_t>, kNumPulses> pulseUntilMs_{};
    std::array<bool, kNumPulses> pulseLit_{};

    // Tap tempo state (UI thread)
    int64_t lastTapMs_ = 0;
    double tapIntervals_[4]{};
    int tapCount_ = 0;

    // Edge detectors for button-style bool switches
    std::atomic<bool> prevBtPlay_{false};
    std::atomic<bool> prevBtNext_{false};
    std::atomic<bool> prevBtPrev_{false};
    std::atomic<bool> prevGrabNow_{false};
    std::atomic<bool> prevExportKit_{false};
    std::atomic<bool> prevFlip_{false};
    std::atomic<bool> prevTapTempo_{false};
    std::atomic<bool> prevJumpLive_{false};
    std::atomic<bool> prevPurgeBuf_{false};
    std::atomic<bool> prevNewKit_{false};
    std::atomic<bool> prevUndoPad_{false};
    std::atomic<bool> prevPlaySlice_{false};

    // Active Export Kit builder state (worker thread + formatValue mutex)
    struct KitSnapshot
    {
        std::array<bts::KitPadSlot, 64> slots{};
        std::string kitName;
        std::string kitDir;
        int padCount = 0;
        int targetPad = 0;
    };
    mutable std::mutex kitMu_;
    std::array<bts::KitPadSlot, 64> activeKitSlots_{};
    std::string activeKitName_;
    std::string activeKitDir_;
    std::string cachedDriveLabel_{"..."};
    std::string exportCfmWhat_;
    std::string exportCfmPath_;
    size_t exportPathOffset_ = 0;
    int64_t nextExportPageMs_ = 0;
    int activeKitPadCount_ = 0;
    std::vector<KitSnapshot> kitUndoStack_;
    uint32_t cachedGrabWavGen_ = 0;
    std::string cachedGrabWavDir_;
    std::string cachedGrabWavBase_;
    std::string cachedGrabWavFile_;

    // Temporary status flash (Header OLED Toast on all 4 pages)
    mutable std::mutex flashMu_;
    std::string flashText_;
    std::atomic<int64_t> flashUntilMs_{0};
    std::atomic<uint32_t> flashSeq_{0};
    std::atomic<int> transportToast_{-1};

    // Audio DSP state
    double sr_ = 44100.0;
    std::atomic<double> lastBpm_{120.0};
    float pitchBendSemis_ = 0.0f;
    float lastBassDb_ = 999.0f;
    float lastMidDb_ = 999.0f;
    float lastTrebleDb_ = 999.0f;
    int   btSignalHold_ = 0;
    int   padMuteHold_ = 0;

    mpc::dsp::StereoBiquad bassEq_;
    mpc::dsp::StereoBiquad midEq_;
    mpc::dsp::StereoBiquad trebleEq_;
    mpc::dsp::Smoother masterSm_, btLevelSm_, btPhoneVolSm_, padLevelSm_, duckSm_, btGateSm_, auditionSm_, pracLoopSm_, samplePlaySm_;
    SamplerVoice voices_[kMaxVoices];
    SamplerVoice sampleAudVoice_;

    // Practice Studio DSP & Coach state (0 allocations in process()!)
    static constexpr int kMaxProcChunk = 512;
    float btBufL_[kMaxProcChunk]{};
    float btBufR_[kMaxProcChunk]{};
    float pracOutL_[kMaxProcChunk]{};
    float pracOutR_[kMaxProcChunk]{};

    mpc::dsp::TimeStretchEngine timeStretch_;
    mpc::dsp::StemFocusProcessor stemFocus_;
    mpc::dsp::StepUpTrainer stepUp_;
    mpc::dsp::GapDropTrainer gapDrop_;
    mpc::dsp::PracticeClickAndDrone pracClickDrone_;
    mpc::dsp::PracticeDrumKit pracDrums_;
    mpc::dsp::PadPocketCoach padPocket_;
    mpc::dsp::PracticeMidiRemote pracMidiRemote_;

    mutable std::mutex pracMu_;
    mpc::dsp::PracticeBookmarkBank bmBank_;

    std::atomic<bool> syncingPracParams_{false};
    std::atomic<bool> stopTapePlayNotifyReq_{false};
    std::atomic<bool> stopPracLoopNotifyReq_{false};
    std::atomic<bool> pracRestartReq_{false};
    std::atomic<bool> pracInfoDirty_{false};
    std::atomic<bool> pracStepInfoDirty_{false};
    std::atomic<bool> pracPocketDirty_{false};
    std::atomic<bool> pracBmConsumePending_{false};
    std::atomic<float> pracManualSpeedReq_{-1.0f};
    std::atomic<float> pracStepSpeedSyncReq_{-1.0f};
    std::atomic<float> pracActiveSpeedPct_{100.0f};
    std::atomic<int> pracBmTapReq_{-1};
    std::atomic<int> pracRemoteCmd_{0};
    std::atomic<uint64_t> pracBmLoopStart_{0};
    std::atomic<uint64_t> pracBmLoopEnd_{0};
    std::atomic<uint64_t> pracAlignedStart_{0};
    std::atomic<uint64_t> pracAlignedEnd_{0};
    std::atomic<double>   pracAlignedBpm_{0.0};
    std::atomic<bool>     pracAlignReq_{false};
    std::atomic<bool>     stemBankDirty_{false};

    double  pracReadPosAbs_ = 0.0;
    bool    prevPracLoopAudio_ = false;
    int64_t pracOutElapsedSamples_ = 0;
    int     pracLoopWrapCount_ = 0;
    int     pracLastBeatIdx_ = -1;
    int     pracLastSubIdx_ = -1;
    int     pracLastBarIdx_ = -1;
    int     pracCountInBeatsLeft_ = 0;
    double  pracCountInSamples_ = 0.0;
};

} // namespace

MPC_PLUGIN_ENTRY(BTSampler)
