// dsp/bt_audio_pipeline.h - Reusable Bluetooth A2DP Audio Pipeline, RTP/SBC Parser,
// Packet-Loss Concealment, Adaptive Jitter Buffer (Cubic Hermite Drift Resampler),
// and BlueZ Multipoint / AVRCP / Pairing State Arbitrator for the Akai MPC Plugin SDK.
//
// SPDX-License-Identifier: MIT
//
// Architecture (clean-room C++17, zero external dependencies, 100% unit-testable on desktop):
//   1. RtpSbcParser:
//      - RFC 3550 RTP v2 validation, CSRC + header extension + RTP padding stripping.
//      - 16-bit modular sequence tracking with duplicate rejection and packet-loss gap counting.
//      - Standard multi-frame AND fragmented A2DP SBC payload reassembly + 0x9C syncword resync.
//      - Smart A2DP SBC capability negotiator (prefers 44.1 kHz Joint Stereo, configurable max
//        bitpool for dual-device 2.4 GHz RF retry headroom).
//   2. PacketLossConcealer (PLC):
//      - Short-history stereo overlap-add damped repetition for 1..6 lost RTP packets or SBC
//        decode errors, plus 32-sample crossfade back into recovered packets (zero clicks!).
//   3. AdaptiveJitterBuffer:
//      - Lock-free 32768-frame SPSC stereo ring buffer (~743 ms @ 44.1 kHz).
//      - RFC 3550 EWMA inter-arrival jitter estimator that automatically scales target fill
//        from ~75 ms (steady iPhone) up to ~165 ms (bursty laptop / multipoint) and computes
//        A2DP Delay Reporting latency (tenths of a millisecond).
//      - 4-point Catmull-Rom Cubic Hermite resampler with gentle PI clock-drift tracking
//        (deadbanded around target fill -> pure unity ratio when steady, clean 48 -> 44.1 kHz).
//      - De-click 128-sample fade-out on underrun and 192-sample fade-in on prime exit.
//   4. BtMultipointArbitrator:
//      - Pure deterministic BlueZ 5 state machine managing pairing lockdown (Discoverable +
//        Pairable + Agent lifecycle), multipoint devices, TryAcquire-first with exponential
//        backoff retries, fire-and-forget Release-before-Acquire with 1.8 s anti-bounce guard,
//        silent-device yield (2.2 s), stalled-socket watchdog (3.5 s), iOS MediaPlayer1.Status
//        quick pause/play recovery, and macOS MediaControl1 AVRCP passthrough fallback.
//
// REALTIME RULE:
//   - AdaptiveJitterBuffer::pop() is strictly lock-free & allocation-free (safe in process()).
//   - All other classes (RtpSbcParser, PacketLossConcealer, AdaptiveJitterBuffer::pushBlock,
//     BtMultipointArbitrator) run on the background Bluetooth worker thread - NEVER in process()!

#ifndef MPC_DSP_BT_AUDIO_PIPELINE_H
#define MPC_DSP_BT_AUDIO_PIPELINE_H

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace mpc {
namespace dsp {

// ---------------------------------------------------------------------------
// 1. A2DP SBC Capability Negotiation & RFC 3550 RTP/SBC Payload Parser
// ---------------------------------------------------------------------------

// Selects an optimal 4-byte A2DP SBC codec configuration from remote capabilities.
// Prefers 44.1 kHz (native MPC rate) -> 48 -> 32 -> 16 kHz, Joint Stereo, 16 blocks,
// 8 subbands, Loudness allocation, and clamps maxBitpool (default 44 = ~280 kbps Joint
// Stereo, giving ~18% extra 2.4 GHz RF retry headroom under multipoint + Wi-Fi).
inline std::vector<uint8_t> selectSbcConfiguration(const std::vector<uint8_t>& caps,
                                                   uint8_t maxBitpool = 44)
{
    if (caps.size() < 4)
        return { 0x21, 0x15, 2, maxBitpool }; // 44.1 kHz Joint Stereo, 16 blk, 8 subb, Loudness

    uint8_t freq = 0x20;
    if      (caps[0] & 0x20) freq = 0x20; // 44.1 kHz
    else if (caps[0] & 0x10) freq = 0x10; // 48 kHz
    else if (caps[0] & 0x40) freq = 0x40; // 32 kHz
    else if (caps[0] & 0x80) freq = 0x80; // 16 kHz

    uint8_t mode = 0x01;
    if      (caps[0] & 0x01) mode = 0x01; // Joint Stereo
    else if (caps[0] & 0x02) mode = 0x02; // Stereo
    else if (caps[0] & 0x04) mode = 0x04; // Dual Channel
    else if (caps[0] & 0x08) mode = 0x08; // Mono

    uint8_t blocks = (caps[1] & 0x10) ? 0x10
                   : ((caps[1] & 0x20) ? 0x20
                   : ((caps[1] & 0x40) ? 0x40 : 0x80));
    uint8_t subb   = (caps[1] & 0x04) ? 0x04 : 0x08;
    uint8_t alloc  = (caps[1] & 0x01) ? 0x01 : 0x02;

    uint8_t minBp = caps[2] > 2 ? caps[2] : 2;
    uint8_t maxBp = caps[3] < maxBitpool ? caps[3] : maxBitpool;
    if (maxBp < minBp) maxBp = minBp;

    return { (uint8_t)(freq | mode), (uint8_t)(blocks | subb | alloc), minBp, maxBp };
}

struct ParsedRtpSbcPacket
{
    bool valid = false;
    bool duplicateOrOld = false;
    bool incompleteFragment = false;
    uint16_t sequence = 0;
    uint32_t timestamp = 0;
    int lostPackets = 0;        // Number of missing RTP packets right before this packet (0..8)
    int numFrames = 0;          // SBC frame count (1..16)
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
};

class RtpSbcParser
{
public:
    void reset()
    {
        hasSeq_ = false;
        lastSeq_ = 0;
        fragActive_ = false;
        fragBuf_.clear();
    }

    ParsedRtpSbcPacket parse(const uint8_t* pkt, size_t len)
    {
        ParsedRtpSbcPacket out;
        if (!pkt || len < 14) return out;

        // RTP version MUST be 2 (top 2 bits = 10b)
        const uint8_t b0 = pkt[0];
        if ((b0 & 0xC0u) != 0x80u) return out;

        const bool hasPad = (b0 & 0x20u) != 0;
        const bool hasExt = (b0 & 0x10u) != 0;
        const size_t cc   = b0 & 0x0Fu;

        // Strip trailing RTP padding bytes if P bit is set
        size_t effLen = len;
        if (hasPad)
        {
            uint8_t padLen = pkt[len - 1];
            if (padLen == 0 || (size_t)padLen >= len - 12) return out;
            effLen -= (size_t)padLen;
        }

        size_t off = 12 + cc * 4;
        if (off > effLen) return out;

        if (hasExt)
        {
            if (off + 4 > effLen) return out;
            uint16_t extWords = (uint16_t)(((uint16_t)pkt[off + 2] << 8) | pkt[off + 3]);
            off += 4 + (size_t)extWords * 4;
        }
        if (off + 2 > effLen) return out;

        const uint16_t seq = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
        const uint32_t ts  = ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16)
                           | ((uint32_t)pkt[6] << 8)  | (uint32_t)pkt[7];
        out.sequence = seq;
        out.timestamp = ts;

        if (hasSeq_)
        {
            int16_t delta = (int16_t)(seq - lastSeq_);
            if (delta <= 0 && delta > -32)
            {
                out.duplicateOrOld = true;
                return out;
            }
            if (delta > 1 && delta <= 32)
            {
                out.lostPackets = std::min<int>(delta - 1, 8);
                fragActive_ = false;
                fragBuf_.clear();
            }
            else if (delta > 32 || delta <= -32)
            {
                // Stream discontinuity / sender sequence reset
                fragActive_ = false;
                fragBuf_.clear();
            }
        }
        hasSeq_ = true;
        lastSeq_ = seq;

        const uint8_t sbcHdr = pkt[off++];
        const uint8_t* data = pkt + off;
        const size_t dataLen = effLen - off;
        if (dataLen == 0) return out;

        // Fragmented A2DP SBC frame (F bit = 0x80, S = 0x40, L = 0x20)
        if (sbcHdr & 0x80u)
        {
            const bool isStart = (sbcHdr & 0x40u) != 0;
            const bool isLast  = (sbcHdr & 0x20u) != 0;
            if (isStart)
            {
                fragBuf_.clear();
                fragActive_ = true;
            }
            if (!fragActive_)
            {
                out.incompleteFragment = true;
                return out;
            }
            if (fragBuf_.size() + dataLen > 4096)
            {
                fragActive_ = false;
                fragBuf_.clear();
                return out;
            }
            fragBuf_.insert(fragBuf_.end(), data, data + dataLen);
            if (!isLast)
            {
                out.incompleteFragment = true;
                return out;
            }
            fragActive_ = false;
            out.valid = true;
            out.numFrames = 1;
            out.payload = fragBuf_.data();
            out.payloadLen = fragBuf_.size();
            return out;
        }

        // Standard unfragmented SBC payload (1..15 frames, or scan if 0)
        fragActive_ = false;
        fragBuf_.clear();

        // Advance to first 0x9C SBC syncword if leading byte was corrupted
        size_t syncOff = 0;
        while (syncOff < dataLen && data[syncOff] != 0x9Cu)
            ++syncOff;
        if (syncOff >= dataLen) return out;

        int nf = (int)(sbcHdr & 0x0Fu);
        if (nf <= 0) nf = 16;

        out.valid = true;
        out.numFrames = nf;
        out.payload = data + syncOff;
        out.payloadLen = dataLen - syncOff;
        return out;
    }

private:
    bool hasSeq_ = false;
    uint16_t lastSeq_ = 0;
    bool fragActive_ = false;
    std::vector<uint8_t> fragBuf_;
};

// ---------------------------------------------------------------------------
// 2. Clean-Room Stereo Packet-Loss Concealer (A2DP PLC)
// ---------------------------------------------------------------------------
class PacketLossConcealer
{
public:
    static constexpr size_t kHistLen = 512; // ~11.6 ms @ 44.1 kHz
    static constexpr int kMaxConcealFrames = 8;

    PacketLossConcealer() { reset(); }

    void reset()
    {
        histL_.fill(0);
        histR_.fill(0);
        histValid_ = 0;
        consecutiveLosses_ = 0;
        lastGoodL_ = 0;
        lastGoodR_ = 0;
    }

    // Feed a validly decoded stereo PCM frame; applies a 32-sample crossfade if recovering from PLC.
    void onGoodFrame(int16_t* pcmL, int16_t* pcmR, int count)
    {
        if (!pcmL || !pcmR || count <= 0) return;

        if (consecutiveLosses_ > 0 && histValid_ > 0)
        {
            const int xfade = std::min(count, 32);
            for (int i = 0; i < xfade; ++i)
            {
                float t = (float)(i + 1) / (float)(xfade + 1);
                float oldL = (float)lastGoodL_ * (1.0f - t);
                float oldR = (float)lastGoodR_ * (1.0f - t);
                pcmL[i] = clampI16(oldL + (float)pcmL[i] * t);
                pcmR[i] = clampI16(oldR + (float)pcmR[i] * t);
            }
            consecutiveLosses_ = 0;
        }

        // Shift tail into history buffer
        if ((size_t)count >= kHistLen)
        {
            std::memcpy(histL_.data(), pcmL + (count - (int)kHistLen), kHistLen * sizeof(int16_t));
            std::memcpy(histR_.data(), pcmR + (count - (int)kHistLen), kHistLen * sizeof(int16_t));
            histValid_ = kHistLen;
        }
        else
        {
            const size_t keep = kHistLen - (size_t)count;
            std::memmove(histL_.data(), histL_.data() + count, keep * sizeof(int16_t));
            std::memmove(histR_.data(), histR_.data() + count, keep * sizeof(int16_t));
            std::memcpy(histL_.data() + keep, pcmL, (size_t)count * sizeof(int16_t));
            std::memcpy(histR_.data() + keep, pcmR, (size_t)count * sizeof(int16_t));
            histValid_ = std::min<size_t>(kHistLen, histValid_ + (size_t)count);
        }
        lastGoodL_ = pcmL[count - 1];
        lastGoodR_ = pcmR[count - 1];
    }

    // Synthesize a smooth damped replacement frame when an RTP packet or SBC frame is lost.
    // Returns false if no history exists or loss burst exceeded kMaxConcealFrames.
    bool conceal(int16_t* outL, int16_t* outR, int count)
    {
        if (!outL || !outR || count <= 0) return false;
        ++consecutiveLosses_;
        if (histValid_ < 32 || consecutiveLosses_ > kMaxConcealFrames)
        {
            // Gently ramp last sample to 0 if just finishing concealment
            for (int i = 0; i < count; ++i)
            {
                float decay = std::max(0.0f, 1.0f - (float)(i + 1) / 32.0f);
                outL[i] = clampI16((float)lastGoodL_ * decay);
                outR[i] = clampI16((float)lastGoodR_ * decay);
            }
            lastGoodL_ = 0;
            lastGoodR_ = 0;
            return false;
        }

        // Exponential attenuation per consecutive lost frame so sustained drops fade softly
        const float startGain = std::pow(0.84f, (float)(consecutiveLosses_ - 1));
        const float endGain   = std::pow(0.84f, (float)consecutiveLosses_);

        // Pick a mirrored / cyclic splice period from the tail of hist_
        const size_t avail = std::min<size_t>(histValid_, (size_t)std::max(64, std::min(count, 256)));
        const size_t base = kHistLen - avail;

        for (int i = 0; i < count; ++i)
        {
            // Ping-pong indexing eliminates sharp jump discontinuities at repetition boundaries!
            size_t period = avail > 1 ? (avail - 1) : 1;
            size_t phase = (size_t)i % (period * 2);
            size_t idx = (phase < period) ? (avail - 1 - phase) : (phase - period);
            size_t hIdx = base + idx;

            float frac = (float)i / (float)std::max(1, count);
            float g = startGain + (endGain - startGain) * frac;
            float sL = (float)histL_[hIdx] * g;
            float sR = (float)histR_[hIdx] * g;

            // Blend first 16 samples from lastGood_ for seamless start edge
            if (i < 16)
            {
                float t = (float)(i + 1) / 17.0f;
                sL = (float)lastGoodL_ * (1.0f - t) + sL * t;
                sR = (float)lastGoodR_ * (1.0f - t) + sR * t;
            }
            outL[i] = clampI16(sL);
            outR[i] = clampI16(sR);
        }
        lastGoodL_ = outL[count - 1];
        lastGoodR_ = outR[count - 1];
        return true;
    }

    int consecutiveLosses() const { return consecutiveLosses_; }

private:
    static int16_t clampI16(float x)
    {
        if (x > 32767.0f) return 32767;
        if (x < -32768.0f) return -32768;
        return (int16_t)std::lrint(x);
    }

    std::array<int16_t, kHistLen> histL_{};
    std::array<int16_t, kHistLen> histR_{};
    size_t histValid_ = 0;
    int consecutiveLosses_ = 0;
    int16_t lastGoodL_ = 0;
    int16_t lastGoodR_ = 0;
};

// ---------------------------------------------------------------------------
// 3. Adaptive Lock-Free Jitter Buffer + 4-Point Cubic Hermite Drift Resampler
// ---------------------------------------------------------------------------
struct BtAudioStats
{
    uint64_t packetsReceived = 0;
    uint64_t packetsLost = 0;
    uint64_t concealedFrames = 0;
    uint64_t underruns = 0;
    uint64_t overruns = 0;
    float    jitterMs = 0.0f;
    float    targetFillMs = 95.0f;
    float    currentFillMs = 0.0f;
    int      inputSampleRate = 44100;
    int      lastBitpool = 0;
};

class AdaptiveJitterBuffer
{
public:
    static constexpr size_t kCapacity         = 32768; // power of 2 (~743 ms @ 44.1 kHz)
    static constexpr size_t kMask             = kCapacity - 1;
    static constexpr size_t kDefaultPrime     = 4096;  // ~93 ms @ 44.1 kHz
    static constexpr size_t kPrimeFrames      = kDefaultPrime;
    static constexpr size_t kUnderrunFadeLen  = 128;   // ~2.9 ms smooth fade-out before empty
    static constexpr size_t kPrimeFadeInLen   = 192;   // ~4.3 ms smooth fade-in after prime

    AdaptiveJitterBuffer() : bufL_(kCapacity, 0.0f), bufR_(kCapacity, 0.0f) {}

    void clear()
    {
        readPos_.store(0, std::memory_order_relaxed);
        writePos_.store(0, std::memory_order_relaxed);
        flushRequested_.store(false, std::memory_order_relaxed);
        primeFrames_.store(kDefaultPrime, std::memory_order_relaxed);
        priming_ = true;
        fadeInRem_ = 0;
        resetResampler(44100.0, 44100.0);
        jitterMs_ = 10.0;
        targetFillMs_ = 95.0;
        lastArrivalMs_ = -1;
        accumInputFrames_ = 0;
    }

    // Safe to call from producer thread while audio thread pops concurrently
    void requestFlush()
    {
        flushRequested_.store(true, std::memory_order_release);
        resetResampler(inRate_, outRate_);
        lastArrivalMs_ = -1;
        accumInputFrames_ = 0;
    }

    void resetResampler(double inRate, double outRate)
    {
        inRate_ = inRate > 8000.0 ? inRate : 44100.0;
        outRate_ = outRate > 8000.0 ? outRate : 44100.0;
        phase_ = 0.0;
        histCount_ = 0;
        hL_.fill(0.0f);
        hR_.fill(0.0f);
        integralErr_ = 0.0;
        lastRatio_ = inRate_ / outRate_;
    }

    size_t availableRead() const
    {
        size_t w = writePos_.load(std::memory_order_acquire);
        size_t r = readPos_.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t availableWrite() const
    {
        size_t w = writePos_.load(std::memory_order_relaxed);
        size_t r = readPos_.load(std::memory_order_acquire);
        return kCapacity - (w - r);
    }

    // Record packet arrival timing (called once per incoming RTP packet on BT worker thread)
    // to dynamically adapt jitter cushion between 75 ms (clean phone) and 165 ms (bursty laptop/multipoint).
    void notePacketArrival(int64_t nowMs, int packetFrames, double inRate, double outRate)
    {
        if (inRate < 8000.0 || outRate < 8000.0 || packetFrames <= 0) return;
        packetsReceived_.fetch_add(1, std::memory_order_relaxed);
        inputRateStat_.store((int)std::lround(inRate), std::memory_order_relaxed);

        if (lastArrivalMs_ >= 0 && nowMs >= lastArrivalMs_)
        {
            double dtMs = (double)(nowMs - lastArrivalMs_);
            double expectedMs = (double)accumInputFrames_ * 1000.0 / inRate;
            if (dtMs <= 450.0 && expectedMs > 0.5)
            {
                double diff = std::fabs(dtMs - expectedMs);
                // RFC 3550 EWMA jitter (fast attack on spikes, gentle decay on calm links)
                double alpha = (diff > jitterMs_) ? 0.18 : 0.03;
                jitterMs_ += alpha * (diff - jitterMs_);
                jitterMs_ = std::max(4.0, std::min(120.0, jitterMs_));
            }
            // Adaptive target cushion: 75 ms floor + 2.0 * jitter, capped at 165 ms
            targetFillMs_ = std::max(75.0, std::min(165.0, 75.0 + jitterMs_ * 2.0));
            size_t primeF = (size_t)std::llround(std::max(60.0, std::min(145.0, targetFillMs_ * 0.80)) * 0.001 * outRate);
            primeFrames_.store(primeF, std::memory_order_relaxed);
            jitterMsStat_.store((float)jitterMs_, std::memory_order_relaxed);
            targetMsStat_.store((float)targetFillMs_, std::memory_order_relaxed);
        }
        lastArrivalMs_ = nowMs;
        accumInputFrames_ = packetFrames;
    }

    void notePacketLoss(int lostPkts, int concealedFrames)
    {
        if (lostPkts > 0) packetsLost_.fetch_add((uint64_t)lostPkts, std::memory_order_relaxed);
        if (concealedFrames > 0) concealedFrames_.fetch_add((uint64_t)concealedFrames, std::memory_order_relaxed);
    }

    void noteBitpool(int bp) { lastBitpool_.store(bp, std::memory_order_relaxed); }

    // Recommended BlueZ MediaTransport1.Delay value in tenths of a millisecond (e.g. 1150 = 115.0 ms)
    uint16_t recommendedDelayTenthsMs() const
    {
        double ms = std::max(60.0, std::min(250.0, (double)targetMsStat_.load(std::memory_order_relaxed) + 15.0));
        return (uint16_t)std::llround(ms * 10.0);
    }

    // Producer (background BT thread): push decoded int16 stereo block through 4-point Catmull-Rom
    // Cubic Hermite resampler with gentle deadbanded PI clock-drift compensation.
    void pushBlock(const int16_t* pcmL, const int16_t* pcmR, int count,
                   double inRate, double outRate)
    {
        if (!pcmL || !pcmR || count <= 0) return;
        if (std::fabs(inRate - inRate_) > 1.0 || std::fabs(outRate - outRate_) > 1.0)
            resetResampler(inRate, outRate);

        const double targetFill = outRate_ * (targetFillMs_ * 0.001);
        const double fill = (double)availableRead();
        double err = (fill - targetFill) / std::max(1.0, targetFill);
        // Gentle +/- 8% deadband avoids unnecessary micro-pitch hunting when link is steady
        if (std::fabs(err) < 0.08) err = 0.0;
        else err = (err > 0.0) ? (err - 0.08) : (err + 0.08);

        integralErr_ = std::max(-0.4, std::min(0.4, integralErr_ + err * 0.0004));
        const double drift = 1.0 + std::max(-0.004, std::min(0.004, err * 0.0022 + integralErr_ * 0.0018));
        const double targetStep = (inRate_ / outRate_) * drift;
        // Slew-limit step ratio per block so drift adjustments are completely inaudible
        lastRatio_ += (targetStep - lastRatio_) * 0.20;
        const double step = lastRatio_;

        constexpr float kScale = 1.0f / 32768.0f;
        for (int i = 0; i < count; ++i)
        {
            const float curL = (float)pcmL[i] * kScale;
            const float curR = (float)pcmR[i] * kScale;

            hL_[0] = hL_[1]; hL_[1] = hL_[2]; hL_[2] = hL_[3]; hL_[3] = curL;
            hR_[0] = hR_[1]; hR_[1] = hR_[2]; hR_[2] = hR_[3]; hR_[3] = curR;

            if (histCount_ < 4)
            {
                ++histCount_;
                if (histCount_ == 1) { hL_.fill(curL); hR_.fill(curR); }
                continue;
            }

            while (phase_ < 1.0)
            {
                const float t = (float)phase_;
                const float oL = cubicHermite(hL_[0], hL_[1], hL_[2], hL_[3], t);
                const float oR = cubicHermite(hR_[0], hR_[1], hR_[2], hR_[3], t);
                pushRaw(oL, oR);
                phase_ += step;
            }
            phase_ -= 1.0;
        }
    }

    // Raw stereo float push (used by pushBlock and unit tests)
    void push(float l, float r) { pushRaw(l, r); }
    void pushRaw(float l, float r)
    {
        size_t wPos = writePos_.load(std::memory_order_relaxed);
        size_t rPos = readPos_.load(std::memory_order_acquire);
        if ((wPos - rPos) >= kCapacity)
        {
            overruns_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        size_t idx = wPos & kMask;
        bufL_[idx] = l;
        bufR_[idx] = r;
        writePos_.store(wPos + 1, std::memory_order_release);
    }

    // Consumer (real-time audio thread): lock-free, allocation-free, click-free pop!
    bool pop(float& l, float& r)
    {
        if (flushRequested_.exchange(false, std::memory_order_acq_rel))
        {
            size_t wPos = writePos_.load(std::memory_order_acquire);
            readPos_.store(wPos, std::memory_order_release);
            priming_ = true;
            fadeInRem_ = 0;
            return false;
        }
        size_t rPos = readPos_.load(std::memory_order_relaxed);
        size_t wPos = writePos_.load(std::memory_order_acquire);
        size_t avail = wPos - rPos;

        if (priming_)
        {
            size_t need = primeFrames_.load(std::memory_order_relaxed);
            if (avail < need) return false;
            priming_ = false;
            fadeInRem_ = kPrimeFadeInLen;
        }
        if (avail == 0)
        {
            priming_ = true;
            fadeInRem_ = 0;
            underruns_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        size_t idx = rPos & kMask;
        float outL = bufL_[idx];
        float outR = bufR_[idx];
        readPos_.store(rPos + 1, std::memory_order_release);

        // Smooth fade-in right after priming completes (~4.3 ms)
        if (fadeInRem_ > 0)
        {
            float g = (float)(kPrimeFadeInLen - fadeInRem_ + 1) / (float)(kPrimeFadeInLen + 1);
            outL *= g;
            outR *= g;
            --fadeInRem_;
        }
        // Smooth de-click ramp-down when buffer is nearly exhausted (~2.9 ms before empty)
        if (avail <= kUnderrunFadeLen)
        {
            float g = (float)(avail - 1) / (float)kUnderrunFadeLen;
            outL *= g;
            outR *= g;
        }

        l = outL;
        r = outR;
        return true;
    }

    BtAudioStats stats(double hostSampleRate) const
    {
        BtAudioStats s;
        s.packetsReceived = packetsReceived_.load(std::memory_order_relaxed);
        s.packetsLost     = packetsLost_.load(std::memory_order_relaxed);
        s.concealedFrames = concealedFrames_.load(std::memory_order_relaxed);
        s.underruns       = underruns_.load(std::memory_order_relaxed);
        s.overruns        = overruns_.load(std::memory_order_relaxed);
        s.jitterMs        = jitterMsStat_.load(std::memory_order_relaxed);
        s.targetFillMs    = targetMsStat_.load(std::memory_order_relaxed);
        double sr = hostSampleRate > 8000.0 ? hostSampleRate : 44100.0;
        s.currentFillMs   = (float)((double)availableRead() * 1000.0 / sr);
        s.inputSampleRate = inputRateStat_.load(std::memory_order_relaxed);
        s.lastBitpool     = lastBitpool_.load(std::memory_order_relaxed);
        return s;
    }

private:
    static inline float cubicHermite(float y0, float y1, float y2, float y3, float t)
    {
        const float c0 = y1;
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + c0;
    }

    std::vector<float> bufL_;
    std::vector<float> bufR_;
    alignas(64) std::atomic<size_t> writePos_{0};
    alignas(64) std::atomic<size_t> readPos_{0};
    std::atomic<bool> flushRequested_{false};
    std::atomic<size_t> primeFrames_{kDefaultPrime};

    // Audio-thread only state
    bool priming_ = true;
    size_t fadeInRem_ = 0;

    // Producer-thread only resampler & jitter estimator state
    double inRate_ = 44100.0;
    double outRate_ = 44100.0;
    double phase_ = 0.0;
    int histCount_ = 0;
    std::array<float, 4> hL_{};
    std::array<float, 4> hR_{};
    double integralErr_ = 0.0;
    double lastRatio_ = 1.0;
    double jitterMs_ = 10.0;
    double targetFillMs_ = 95.0;
    int64_t lastArrivalMs_ = -1;
    int accumInputFrames_ = 0;

    // Lock-free telemetry atomics
    std::atomic<uint64_t> packetsReceived_{0};
    std::atomic<uint64_t> packetsLost_{0};
    std::atomic<uint64_t> concealedFrames_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> overruns_{0};
    std::atomic<float> jitterMsStat_{10.0f};
    std::atomic<float> targetMsStat_{95.0f};
    std::atomic<int> inputRateStat_{44100};
    std::atomic<int> lastBitpool_{0};
};

// ---------------------------------------------------------------------------
// 4. Deterministic BlueZ 5 Multipoint / AVRCP / Pairing State Arbitrator
// ---------------------------------------------------------------------------
enum class BtActionType
{
    SetAdapterBool,       // key = prop ("Discoverable"/"Pairable"), boolVal
    SetAdapterU32,        // key = prop ("DiscoverableTimeout"/"PairableTimeout"), u32Val
    SetAdapterAlias,      // text = alias string
    RegisterAgent,        // register NoInputNoOutput + RequestDefaultAgent
    UnregisterAgent,      // unregister agent so pairing door is locked
    SetDeviceTrusted,     // path = devPath, boolVal = true
    TryAcquireTransport,  // path = transportPath (race-free BlueZ 5 preferred acquire!)
    AcquireTransport,     // path = transportPath (explicit fallback acquire)
    ReleaseTransport,     // path = transportPath (fire-and-forget NO_REPLY_EXPECTED)
    CloseLocalFd,         // close active socket FD + flush ring buffer
    SendAvrcpPlayer,      // path = playerPath, key = "Play"/"Pause"/"Next"/"Previous"
    SendAvrcpControl,     // path = devPath, key = "Play"/"Pause"/"Next"/"Previous" (macOS fallback)
    QueryTransportState,  // path = transportPath (idle watchdog self-healing probe)
    QueryTransportVolume, // path = transportPath
    ReportTransportDelay  // path = transportPath (writes Delay in 1/10 ms)
};

struct BtAction
{
    BtActionType type = BtActionType::CloseLocalFd;
    std::string path;
    std::string key;
    std::string text;
    bool boolVal = false;
    uint32_t u32Val = 0;
};

enum class BtUserAvrcpCmd
{
    PlayPause,
    Play,
    Pause,
    Next,
    Previous
};

struct BtDeviceRecord
{
    std::string name;
    bool connected = false;
    bool hasMediaControl = false; // org.bluez.MediaControl1 fallback (macOS!)
    std::string transportPath;
    std::string transportState;   // "idle", "pending", "active"
    std::string playerPath;
    std::string playerStatus;     // "playing", "paused", "stopped"
    std::string trackTitle;
    std::string trackArtist;
    int volume = 127;
};

class BtMultipointArbitrator
{
public:
    static constexpr int64_t kReleaseBounceMs  = 1800; // Block immediate CoreAudio bounce-back
    static constexpr int64_t kStreamIdleMs     = 1200; // Mark streaming=false after 1.2s no packets
    static constexpr int64_t kSilentYieldMs    = 2200; // Yield silent laptop to waiting phone
    static constexpr int64_t kStalledSocketMs  = 3500; // Release dead/stalled FD
    static constexpr int64_t kIdleProbePeriodMs = 2000;
    static constexpr int64_t kPairKeepaliveMs  = 4000;

    void reset()
    {
        devices_.clear();
        activeDevice_.clear();
        targetTransport_.clear();
        targetTransportState_.clear();
        acquiredTransport_.clear();
        lastReleasedTransport_.clear();
        lastReleasedMs_ = 0;
        hasOpenFd_ = false;
        streaming_ = false;
        pairMode_ = false;
        pairModeApplied_ = false;
        agentRegistered_ = false;
        origAlias_.clear();
        currentAlias_.clear();
        pendingAcquire_ = false;
        preferDirectAcquire_ = false;
        acquireRetriesLeft_ = 0;
        nextAcquireMs_ = 0;
        lastPacketMs_ = 0;
        lastAudioMs_ = 0;
        lastStateProbeMs_ = 0;
        lastPairKeepaliveMs_ = 0;
        stageNote_.clear();
        trackChangeSeq_ = 0;
    }

    bool hasDueAcquire(int64_t nowMs) const
    {
        return pendingAcquire_ && !hasOpenFd_ && !targetTransport_.empty()
            && (nextAcquireMs_ == 0 || nowMs >= nextAcquireMs_);
    }

    void drainDueAcquire(int64_t nowMs, std::vector<BtAction>& out)
    {
        if (!hasDueAcquire(nowMs)) return;
        pendingAcquire_ = false;
        nextAcquireMs_ = 0;
        BtActionType act = preferDirectAcquire_
            ? BtActionType::AcquireTransport
            : BtActionType::TryAcquireTransport;
        preferDirectAcquire_ = false;
        out.push_back({ act, targetTransport_, "", "", false, 0 });
    }

    // --- Accessors ---
    const std::string& activeDevice() const { return activeDevice_; }
    const std::string& targetTransport() const { return targetTransport_; }
    const std::string& acquiredTransport() const { return acquiredTransport_; }
    const std::string& stageNote() const { return stageNote_; }
    bool hasOpenFd() const { return hasOpenFd_; }
    bool isStreaming() const { return streaming_; }
    bool isPairMode() const { return pairMode_; }
    int  connectedCount() const
    {
        int n = 0;
        for (const auto& kv : devices_)
            if (kv.second.connected || !kv.second.transportPath.empty()) ++n;
        return n;
    }
    bool isConnected() const { return connectedCount() > 0; }
    uint32_t trackChangeSeq() const { return trackChangeSeq_; }

    const BtDeviceRecord* activeRecord() const
    {
        auto it = devices_.find(activeDevice_);
        return (it != devices_.end()) ? &it->second : nullptr;
    }

    int activeVolume() const
    {
        const auto* r = activeRecord();
        return r ? r->volume : 127;
    }

    std::string activeName() const
    {
        const auto* r = activeRecord();
        return r ? r->name : std::string();
    }

    std::string activeTitle() const
    {
        const auto* r = activeRecord();
        return r ? r->trackTitle : std::string();
    }

    std::string activeArtist() const
    {
        const auto* r = activeRecord();
        return r ? r->trackArtist : std::string();
    }

    // --- Adapter & Pairing Lifecycle ---
    void onAdapterAliasObserved(const std::string& alias)
    {
        currentAlias_ = alias;
        if (origAlias_.empty() && !alias.empty() && alias != "MPC BT Sampler")
            origAlias_ = alias;
    }

    void onAdapterReady(bool wantPairMode, int64_t nowMs, std::vector<BtAction>& out)
    {
        pairMode_ = wantPairMode;
        if (wantPairMode)
        {
            emitEnablePairMode(nowMs, out);
        }
        else
        {
            // Strictly close the pairing door on startup (clears stale BlueZ state!)
            out.push_back({ BtActionType::SetAdapterBool, "", "Discoverable", "", false, 0 });
            out.push_back({ BtActionType::SetAdapterBool, "", "Pairable", "", false, 0 });
            if (agentRegistered_)
            {
                out.push_back({ BtActionType::UnregisterAgent, "", "", "", false, 0 });
                agentRegistered_ = false;
            }
            pairModeApplied_ = false;
        }
        if (activeDevice_.empty())
            selectFallbackDevice(nowMs, out);
        else if (!targetTransport_.empty() && targetTransportState_ == "pending" && !hasOpenFd_)
            scheduleAcquire(nowMs, 6, 0, false);
    }

    void onPairModeChanged(bool wantPairMode, int64_t nowMs, std::vector<BtAction>& out)
    {
        if (wantPairMode == pairMode_ && pairModeApplied_ == wantPairMode) return;
        pairMode_ = wantPairMode;
        stageNote_.clear();
        if (wantPairMode)
            emitEnablePairMode(nowMs, out);
        else
            emitDisablePairMode(out);
    }

    void onTeardown(int64_t nowMs, std::vector<BtAction>& out)
    {
        if (hasOpenFd_ || !acquiredTransport_.empty())
            emitReleaseAndClose(true, nowMs, out);
        if (pairModeApplied_ || pairMode_)
            emitDisablePairMode(out);
        else if (agentRegistered_)
        {
            out.push_back({ BtActionType::UnregisterAgent, "", "", "", false, 0 });
            agentRegistered_ = false;
        }
        reset();
    }

    // --- Device, Player, Control & Transport Events ---
    void onDeviceName(const std::string& devPath, const std::string& name, bool isAlias)
    {
        if (devPath.empty() || name.empty()) return;
        auto& rec = devices_[devPath];
        if (isAlias || rec.name.empty())
            rec.name = name;
    }

    void onMediaControlPresent(const std::string& devPath)
    {
        if (devPath.empty()) return;
        devices_[devPath].hasMediaControl = true;
    }

    void onDeviceConnected(const std::string& devPath, bool connected, int64_t nowMs, std::vector<BtAction>& out)
    {
        if (devPath.empty()) return;
        auto& rec = devices_[devPath];
        rec.connected = connected;
        if (connected)
        {
            out.push_back({ BtActionType::SetDeviceTrusted, devPath, "Trusted", "", true, 0 });
            // Only foreground a newly connected idle device if no device is already active/pending
            if (activeDevice_.empty() && !hasOpenFd_ && !streaming_)
                activateDevice(devPath);
        }
        else
        {
            bool wasActive = (devPath == activeDevice_);
            std::string deadTp = rec.transportPath;
            rec.transportPath.clear();
            rec.transportState.clear();
            rec.playerPath.clear();
            rec.playerStatus.clear();
            rec.trackTitle.clear();
            rec.trackArtist.clear();
            rec.hasMediaControl = false;
            if (wasActive || (!deadTp.empty() && deadTp == acquiredTransport_))
            {
                emitReleaseAndClose(false, nowMs, out);
                targetTransport_.clear();
                targetTransportState_.clear();
                selectFallbackDevice(nowMs, out);
            }
        }
    }

    void onDeviceRemoved(const std::string& devPath, int64_t nowMs, std::vector<BtAction>& out)
    {
        auto it = devices_.find(devPath);
        if (it != devices_.end()) devices_.erase(it);
        if (devPath == activeDevice_)
        {
            emitReleaseAndClose(false, nowMs, out);
            targetTransport_.clear();
            targetTransportState_.clear();
            selectFallbackDevice(nowMs, out);
        }
    }

    void onTransportConfigured(const std::string& devPath, const std::string& tpath,
                               const std::string& state, int64_t nowMs, std::vector<BtAction>& out)
    {
        (void)out;
        if (devPath.empty() || tpath.empty()) return;
        auto& rec = devices_[devPath];
        rec.transportPath = tpath;
        rec.transportState = state;
        rec.connected = true;
        if (!hasOpenFd_ && !streaming_ && targetTransport_ != tpath)
        {
            targetTransport_ = tpath;
            targetTransportState_ = state;
            activateDevice(devPath);
            if (state == "pending")
                scheduleAcquire(nowMs, 6, 0, false);
        }
    }

    void onTransportState(const std::string& devPath, const std::string& tpath,
                          const std::string& state, int64_t nowMs, std::vector<BtAction>& out)
    {
        if (devPath.empty() || tpath.empty()) return;
        auto& rec = devices_[devPath];
        rec.transportPath = tpath;
        rec.transportState = state;
        rec.connected = true;

        if (state == "pending")
        {
            // Ignore immediate bounce-back from a device we JUST released during a switch!
            if (connectedCount() > 1 && tpath != targetTransport_ && isInBounceCooldown(tpath, nowMs))
                return;

            if (tpath != targetTransport_)
            {
                // Seamless multi-device takeover: pause old player, release old transport, acquire new!
                if (!activeDevice_.empty() && activeDevice_ != devPath)
                    emitPauseForDevice(activeDevice_, out);
                bool releasedOld = (hasOpenFd_ || !acquiredTransport_.empty());
                if (releasedOld)
                    emitReleaseAndClose(true, nowMs, out);
                targetTransport_ = tpath;
                targetTransportState_ = state;
                activateDevice(devPath);
                // Tiny 40 ms settle when releasing another device lets BlueZ close the old L2CAP cleanly
                scheduleAcquire(nowMs, 6, releasedOld ? 40 : 0, false);
            }
            else
            {
                targetTransportState_ = state;
                if (!hasOpenFd_)
                    scheduleAcquire(nowMs, 6, 0, false);
            }
        }
        else if (tpath == targetTransport_ || targetTransport_.empty())
        {
            targetTransport_ = tpath;
            targetTransportState_ = state;
            if (activeDevice_.empty()) activateDevice(devPath);
            if (state == "idle")
            {
                if (hasOpenFd_ || !acquiredTransport_.empty())
                    emitReleaseAndClose(false, nowMs, out);
                switchToAnyReadyPeer(nowMs, false, out);
            }
            else if (state == "active" && !hasOpenFd_)
            {
                scheduleAcquire(nowMs, 4, 150, true);
            }
        }
    }

    void onTransportVolume(const std::string& devPath, int volume0to127)
    {
        if (devPath.empty()) return;
        int clamped = std::max(0, std::min(127, volume0to127));
        devices_[devPath].volume = clamped;
    }

    void onTransportRemoved(const std::string& devPath, const std::string& tpath,
                            int64_t nowMs, std::vector<BtAction>& out)
    {
        auto it = devices_.find(devPath);
        if (it != devices_.end() && it->second.transportPath == tpath)
        {
            it->second.transportPath.clear();
            it->second.transportState.clear();
        }
        if (tpath == targetTransport_ || tpath == acquiredTransport_)
        {
            emitReleaseAndClose(false, nowMs, out);
            targetTransport_.clear();
            targetTransportState_.clear();
            stageNote_.clear();
            selectFallbackDevice(nowMs, out);
        }
    }

    void onPlayerAdded(const std::string& devPath, const std::string& playerPath)
    {
        if (devPath.empty() || playerPath.empty()) return;
        devices_[devPath].playerPath = playerPath;
        if (activeDevice_.empty()) activateDevice(devPath);
    }

    void onPlayerStatus(const std::string& devPath, const std::string& status,
                        int64_t nowMs, std::vector<BtAction>& out)
    {
        if (devPath.empty()) return;
        auto& rec = devices_[devPath];
        std::string prevStatus = rec.playerStatus;
        rec.playerStatus = status;

        // Recover iOS quick Pause -> Play (often skips AVDTP SUSPEND/START!) and honor Play on another device
        if (status == "playing" && !rec.transportPath.empty())
        {
            bool isActive = (devPath == activeDevice_);
            if (!isActive && prevStatus != "playing")
            {
                if (!activeDevice_.empty())
                    emitPauseForDevice(activeDevice_, out);
                if (hasOpenFd_ || !acquiredTransport_.empty())
                    emitReleaseAndClose(true, nowMs, out);
                targetTransport_ = rec.transportPath;
                targetTransportState_ = rec.transportState;
                activateDevice(devPath);
                scheduleAcquire(nowMs, 6, 0, rec.transportState != "pending");
            }
            else if (isActive && !hasOpenFd_)
            {
                targetTransport_ = rec.transportPath;
                scheduleAcquire(nowMs, 6, 0, rec.transportState != "pending");
            }
        }
    }

    void onPlayerTrack(const std::string& devPath, const std::string& title, const std::string& artist)
    {
        if (devPath.empty()) return;
        auto& rec = devices_[devPath];
        bool changed = (title != rec.trackTitle || artist != rec.trackArtist);
        rec.trackTitle = title;
        rec.trackArtist = artist;
        if (changed && devPath == activeDevice_)
            ++trackChangeSeq_;
    }

    void onPlayerRemoved(const std::string& devPath, const std::string& playerPath)
    {
        auto it = devices_.find(devPath);
        if (it != devices_.end() && it->second.playerPath == playerPath)
        {
            it->second.playerPath.clear();
            it->second.playerStatus.clear();
            it->second.trackTitle.clear();
            it->second.trackArtist.clear();
        }
    }

    // --- Transport Acquire / Audio Activity / Hangup Feedback ---
    void onAcquireResult(const std::string& tpath, bool succeeded, const std::string& shortErr,
                         bool wasTryAcquire, int64_t nowMs, std::vector<BtAction>& out)
    {
        if (succeeded)
        {
            hasOpenFd_ = true;
            acquiredTransport_ = tpath;
            targetTransport_ = tpath;
            streaming_ = true;
            lastPacketMs_ = nowMs;
            lastAudioMs_ = nowMs;
            acquireRetriesLeft_ = 0;
            pendingAcquire_ = false;
            nextAcquireMs_ = 0;
            stageNote_.clear();
            out.push_back({ BtActionType::ReportTransportDelay, tpath, "Delay", "", false, 0 });
            out.push_back({ BtActionType::QueryTransportVolume, tpath, "Volume", "", false, 0 });
            return;
        }

        // Failure: if TryAcquire failed with NotAvailable while player reports playing, allow one Acquire fallback
        if (tpath == targetTransport_ && acquireRetriesLeft_ > 1)
        {
            --acquireRetriesLeft_;
            static const int64_t kBackoffMs[6] = { 200, 300, 450, 650, 850, 1000 };
            int idx = std::max(0, std::min(5, 6 - acquireRetriesLeft_));
            pendingAcquire_ = true;
            nextAcquireMs_ = nowMs + kBackoffMs[idx];
            // If TryAcquire failed because BlueZ didn't mark state="pending" (e.g. iOS resume), try Acquire next
            if (wasTryAcquire && (shortErr == "NotAvaila" || shortErr == "NotAuthor"))
            {
                const auto* rec = activeRecord();
                if (rec && rec->playerStatus == "playing")
                    preferDirectAcquire_ = true;
            }
        }
        else
        {
            acquireRetriesLeft_ = 0;
            pendingAcquire_ = false;
            nextAcquireMs_ = 0;
            if (!shortErr.empty() && shortErr != "NotAuthor" && shortErr != "NotAvaila")
                stageNote_ = "Acq:" + shortErr;
        }
    }

    void onAudioPacketDecoded(int64_t nowMs, bool nonSilent)
    {
        if (!hasOpenFd_) return;
        lastPacketMs_ = nowMs;
        if (nonSilent) lastAudioMs_ = nowMs;
        if (!streaming_) streaming_ = true;
    }

    void onTransportHangup(int64_t nowMs, std::vector<BtAction>& out)
    {
        emitReleaseAndClose(false, nowMs, out);
        switchToAnyReadyPeer(nowMs, false, out);
    }

    void onQueriedTransportState(const std::string& devPath, const std::string& tpath,
                                 const std::string& liveState, int64_t nowMs, std::vector<BtAction>& out)
    {
        (void)out;
        if (liveState.empty()) return;
        auto it = devices_.find(devPath);
        if (it != devices_.end())
            it->second.transportState = liveState;
        if (tpath == targetTransport_)
            targetTransportState_ = liveState;

        if (!hasOpenFd_ && liveState == "pending")
        {
            if (connectedCount() > 1 && isInBounceCooldown(tpath, nowMs)) return;
            targetTransport_ = tpath;
            targetTransportState_ = liveState;
            activateDevice(devPath);
            scheduleAcquire(nowMs, 4, 0, false);
        }
    }

    // --- User Transport Commands (SPEAKER / CAPTURE) ---
    void onUserAvrcp(BtUserAvrcpCmd cmd, int64_t nowMs, std::vector<BtAction>& out)
    {
        const auto* rec = activeRecord();
        if (!rec) return;

        bool currentlyPlaying = (rec->playerStatus == "playing" || streaming_);
        std::string method;
        bool wantResumeAcquire = false;

        switch (cmd)
        {
            case BtUserAvrcpCmd::PlayPause:
                method = currentlyPlaying ? "Pause" : "Play";
                wantResumeAcquire = !currentlyPlaying;
                break;
            case BtUserAvrcpCmd::Play:
                if (currentlyPlaying) return; // Never pause an already-playing device!
                method = "Play";
                wantResumeAcquire = true;
                break;
            case BtUserAvrcpCmd::Pause:
                if (!currentlyPlaying) return; // Never resume an already-paused device!
                method = "Pause";
                break;
            case BtUserAvrcpCmd::Next:     method = "Next"; break;
            case BtUserAvrcpCmd::Previous: method = "Previous"; break;
        }

        if (!rec->playerPath.empty())
            out.push_back({ BtActionType::SendAvrcpPlayer, rec->playerPath, method, "", false, 0 });
        else if (rec->hasMediaControl)
            out.push_back({ BtActionType::SendAvrcpControl, activeDevice_, method, "", false, 0 });

        if (wantResumeAcquire && !hasOpenFd_ && !targetTransport_.empty())
            scheduleAcquire(nowMs, 5, 150, false);
    }

    // --- Periodic Tick / Self-Healing Watchdog (called from worker loop) ---
    void onTick(int64_t nowMs, std::vector<BtAction>& out)
    {
        // 1. Pair Mode keepalive ONLY when pairMode is ON and not streaming
        if (pairMode_ && !streaming_ && (nowMs - lastPairKeepaliveMs_) >= kPairKeepaliveMs)
        {
            lastPairKeepaliveMs_ = nowMs;
            out.push_back({ BtActionType::SetAdapterBool, "", "Pairable", "", true, 0 });
            out.push_back({ BtActionType::SetAdapterU32,  "", "DiscoverableTimeout", "", false, 0 });
            out.push_back({ BtActionType::SetAdapterBool, "", "Discoverable", "", true, 0 });
        }

        // 2. Scheduled acquire execution (with backoff)
        drainDueAcquire(nowMs, out);

        // 3. Active transport health watchdog (stalled socket & silent laptop yield)
        if (hasOpenFd_)
        {
            int64_t sincePkt = nowMs - lastPacketMs_;
            int64_t sinceAudio = nowMs - lastAudioMs_;

            if (sincePkt > kStreamIdleMs && streaming_)
                streaming_ = false;

            if (sincePkt > kStalledSocketMs)
            {
                emitReleaseAndClose(true, nowMs, out);
                switchToAnyReadyPeer(nowMs, false, out);
                return;
            }

            // Silent CoreAudio hold yield: if active device sends only silence for > 2.2s while a peer wants audio
            if (sinceAudio > kSilentYieldMs)
            {
                for (const auto& kv : devices_)
                {
                    if (kv.first != activeDevice_ && !kv.second.transportPath.empty() &&
                        (kv.second.transportState == "pending" || kv.second.playerStatus == "playing") &&
                        !isInBounceCooldown(kv.second.transportPath, nowMs))
                    {
                        emitPauseForDevice(activeDevice_, out);
                        emitReleaseAndClose(true, nowMs, out);
                        targetTransport_ = kv.second.transportPath;
                        targetTransportState_ = kv.second.transportState;
                        activateDevice(kv.first);
                        scheduleAcquire(nowMs, 6, 0, kv.second.transportState != "pending");
                        return;
                    }
                }
            }
            return;
        }

        // 4. Idle self-healing: acquire any waiting peer or periodically probe live BlueZ transport states
        if (pendingAcquire_) return;

        for (const auto& kv : devices_)
        {
            if (!kv.second.transportPath.empty() && kv.second.transportState == "pending")
            {
                if (connectedCount() > 1 && isInBounceCooldown(kv.second.transportPath, nowMs))
                    continue;
                targetTransport_ = kv.second.transportPath;
                targetTransportState_ = "pending";
                activateDevice(kv.first);
                scheduleAcquire(nowMs, 6, 0, false);
                return;
            }
        }

        if ((nowMs - lastStateProbeMs_) >= kIdleProbePeriodMs)
        {
            lastStateProbeMs_ = nowMs;
            // Prioritize AVRCP "playing" devices first, then activeDevice_, then any other transport
            std::vector<std::string> order;
            for (const auto& kv : devices_)
                if (!kv.second.transportPath.empty() && kv.second.playerStatus == "playing")
                    order.push_back(kv.first);
            if (!activeDevice_.empty())
                order.push_back(activeDevice_);
            for (const auto& kv : devices_)
                if (!kv.second.transportPath.empty())
                    order.push_back(kv.first);

            std::string seen;
            for (const auto& dev : order)
            {
                auto it = devices_.find(dev);
                if (it == devices_.end() || it->second.transportPath.empty()) continue;
                const std::string& tp = it->second.transportPath;
                if (tp == seen) continue;
                if (connectedCount() > 1 && isInBounceCooldown(tp, nowMs)) continue;
                seen = tp;
                out.push_back({ BtActionType::QueryTransportState, tp, dev, "", false, 0 });
            }
        }
    }

private:
    bool isInBounceCooldown(const std::string& tpath, int64_t nowMs) const
    {
        return !tpath.empty() && tpath == lastReleasedTransport_ && (nowMs - lastReleasedMs_) < kReleaseBounceMs;
    }

    void scheduleAcquire(int64_t nowMs, int retries, int64_t delayMs, bool directAcquire)
    {
        pendingAcquire_ = true;
        if (retries > acquireRetriesLeft_) acquireRetriesLeft_ = retries;
        nextAcquireMs_ = delayMs > 0 ? (nowMs + delayMs) : 0;
        preferDirectAcquire_ = directAcquire;
    }

    void activateDevice(const std::string& devPath)
    {
        if (devPath != activeDevice_)
        {
            activeDevice_ = devPath;
            ++trackChangeSeq_;
        }
    }

    void emitEnablePairMode(int64_t nowMs, std::vector<BtAction>& out)
    {
        if (!agentRegistered_)
        {
            out.push_back({ BtActionType::RegisterAgent, "", "", "", false, 0 });
            agentRegistered_ = true;
        }
        out.push_back({ BtActionType::SetAdapterAlias, "", "Alias", "MPC BT Sampler", false, 0 });
        out.push_back({ BtActionType::SetAdapterU32,   "", "PairableTimeout", "", false, 0 });
        out.push_back({ BtActionType::SetAdapterBool,  "", "Pairable", "", true, 0 });
        out.push_back({ BtActionType::SetAdapterU32,   "", "DiscoverableTimeout", "", false, 0 });
        out.push_back({ BtActionType::SetAdapterBool,  "", "Discoverable", "", true, 0 });
        pairModeApplied_ = true;
        lastPairKeepaliveMs_ = nowMs;
    }

    void emitDisablePairMode(std::vector<BtAction>& out)
    {
        out.push_back({ BtActionType::SetAdapterBool, "", "Discoverable", "", false, 0 });
        out.push_back({ BtActionType::SetAdapterBool, "", "Pairable", "", false, 0 });
        if (agentRegistered_)
        {
            out.push_back({ BtActionType::UnregisterAgent, "", "", "", false, 0 });
            agentRegistered_ = false;
        }
        if (!origAlias_.empty())
            out.push_back({ BtActionType::SetAdapterAlias, "", "Alias", origAlias_, false, 0 });
        pairModeApplied_ = false;
    }

    void emitPauseForDevice(const std::string& devPath, std::vector<BtAction>& out)
    {
        auto it = devices_.find(devPath);
        if (it == devices_.end()) return;
        if (!it->second.playerPath.empty())
            out.push_back({ BtActionType::SendAvrcpPlayer, it->second.playerPath, "Pause", "", false, 0 });
        else if (it->second.hasMediaControl)
            out.push_back({ BtActionType::SendAvrcpControl, devPath, "Pause", "", false, 0 });
    }

    void emitReleaseAndClose(bool sendRelease, int64_t nowMs, std::vector<BtAction>& out)
    {
        if (hasOpenFd_)
        {
            out.push_back({ BtActionType::CloseLocalFd, acquiredTransport_, "", "", false, 0 });
            hasOpenFd_ = false;
        }
        if (sendRelease && !acquiredTransport_.empty())
        {
            out.push_back({ BtActionType::ReleaseTransport, acquiredTransport_, "", "", false, 0 });
            lastReleasedTransport_ = acquiredTransport_;
            lastReleasedMs_ = nowMs;
        }
        acquiredTransport_.clear();
        streaming_ = false;
    }

    void selectFallbackDevice(int64_t nowMs, std::vector<BtAction>& out)
    {
        std::string bestDev;
        int bestScore = 0;
        for (const auto& kv : devices_)
        {
            const auto& d = kv.second;
            int score = 0;
            if (!d.transportPath.empty() && d.transportState == "pending") score = 4;
            else if (!d.transportPath.empty() && d.playerStatus == "playing") score = 3;
            else if (!d.transportPath.empty()) score = 2;
            else if (d.connected) score = 1;
            if (score > bestScore)
            {
                bestScore = score;
                bestDev = kv.first;
            }
        }
        if (!bestDev.empty())
        {
            activateDevice(bestDev);
            const auto& slot = devices_[bestDev];
            targetTransport_ = slot.transportPath;
            targetTransportState_ = slot.transportState;
            if ((targetTransportState_ == "pending" || slot.playerStatus == "playing")
                && !hasOpenFd_ && !targetTransport_.empty())
            {
                scheduleAcquire(nowMs, 6, 0, targetTransportState_ != "pending");
            }
        }
        else
        {
            activateDevice("");
            targetTransport_.clear();
            targetTransportState_.clear();
        }
        (void)out;
    }

    void switchToAnyReadyPeer(int64_t nowMs, bool allowCooldown, std::vector<BtAction>& out)
    {
        for (const auto& kv : devices_)
        {
            if (kv.first != activeDevice_ && !kv.second.transportPath.empty() && kv.second.transportState == "pending")
            {
                if (!allowCooldown && isInBounceCooldown(kv.second.transportPath, nowMs)) continue;
                targetTransport_ = kv.second.transportPath;
                targetTransportState_ = "pending";
                activateDevice(kv.first);
                scheduleAcquire(nowMs, 6, 0, false);
                return;
            }
        }
        for (const auto& kv : devices_)
        {
            if (kv.first != activeDevice_ && !kv.second.transportPath.empty() && kv.second.playerStatus == "playing")
            {
                if (!allowCooldown && isInBounceCooldown(kv.second.transportPath, nowMs)) continue;
                targetTransport_ = kv.second.transportPath;
                targetTransportState_ = kv.second.transportState;
                activateDevice(kv.first);
                scheduleAcquire(nowMs, 6, 0, true);
                return;
            }
        }
        (void)out;
    }

    std::map<std::string, BtDeviceRecord> devices_;
    std::string activeDevice_;
    std::string targetTransport_;
    std::string targetTransportState_;
    std::string acquiredTransport_;
    std::string lastReleasedTransport_;
    int64_t lastReleasedMs_ = 0;

    bool hasOpenFd_ = false;
    bool streaming_ = false;
    bool pairMode_ = false;
    bool pairModeApplied_ = false;
    bool agentRegistered_ = false;
    std::string origAlias_;
    std::string currentAlias_;

    bool pendingAcquire_ = false;
    bool preferDirectAcquire_ = false;
    int acquireRetriesLeft_ = 0;
    int64_t nextAcquireMs_ = 0;
    int64_t lastPacketMs_ = 0;
    int64_t lastAudioMs_ = 0;
    int64_t lastStateProbeMs_ = 0;
    int64_t lastPairKeepaliveMs_ = 0;
    std::string stageNote_;
    uint32_t trackChangeSeq_ = 0;
};

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_BT_AUDIO_PIPELINE_H
