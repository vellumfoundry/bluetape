// bt_a2dp.h - Hardened Linux BlueZ 5 A2DP Sink + AVRCP MediaPlayer/MediaControl + SBC worker.
//
// Uses the project's audio pipeline in src/dsp/bt_audio_pipeline.h:
//   - RtpSbcParser (RFC 3550 + RTP padding + fragmented SBC + seq-loss tracking)
//   - PacketLossConcealer (overlap-add damped stereo PLC + 32-sample recovery crossfade)
//   - AdaptiveJitterBuffer (32768-frame lock-free SPSC ring, dynamic 75..165 ms jitter cushion,
//     4-point Catmull-Rom Cubic Hermite drift resampler, de-click underrun/prime fades)
//   - BtMultipointArbitrator (transport arbitration only, TryAcquire-first + exponential backoff,
//     Release-before-Acquire + 1.8 s anti-bounce guard, 2.2 s silent-laptop yield, 3.5 s stalled
//     socket watchdog, iOS quick pause->play recovery, macOS MediaControl1 fallback)
//
// Connects to the MPC's running BlueZ daemon over /run/dbus/system_bus_socket
// without modifying any system files or linking external shared libraries.

#ifndef BT_SAMPLER_BT_A2DP_H
#define BT_SAMPLER_BT_A2DP_H

#include "dsp/bt_audio_pipeline.h"
#include "bt_adapter.h"
#include "libsbc/sbc.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__) || defined(BTS_TEST_BLUEZ)
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace bts {

// Expose the reusable SDK jitter buffer cleanly in bts namespace for tests & callers
using StereoRingBuffer = mpc::dsp::AdaptiveJitterBuffer;

// ---------------------------------------------------------------------------
// BlueZ 5 A2DP Sink + AVRCP Worker
// ---------------------------------------------------------------------------
class BluetoothA2dpSink
{
#ifdef BTS_OFFLINE_TEST
    friend struct SamplerFixture;
#endif
public:
    BluetoothA2dpSink()
    {
        sbc_reset(&sbc_);
        static std::atomic<uint32_t> sCounter{1};
        uint32_t id = sCounter.fetch_add(1, std::memory_order_relaxed);
#ifdef __linux__
        unsigned pid = (unsigned)::getpid();
#else
        unsigned pid = 1;
#endif
        char buf[96];
        std::snprintf(buf, sizeof(buf), "/com/vellum/btsampler_%u_%u/a2dp_sink", pid, id);
        endpointPath_ = buf;
        std::snprintf(buf, sizeof(buf), "/com/vellum/btsampler_%u_%u/agent", pid, id);
        agentPath_ = buf;
    }

    ~BluetoothA2dpSink() { stop(); }

    void setHostSampleRate(double sr)
    {
        hostSampleRate_.store(sr > 8000.0 ? sr : 44100.0, std::memory_order_relaxed);
    }

    void start()
    {
        if (running_.exchange(true)) return;
        stopRequested_.store(false, std::memory_order_release);
#ifdef __linux__
        openWakePipe();
        setStatus("Starting...");
        worker_ = std::thread([this]() { runLoop(); });
#else
        setStatus("Desktop Sim");
#endif
    }

    void stop()
    {
        if (!running_.exchange(false)) return;
        stopRequested_.store(true, std::memory_order_release);
#ifdef __linux__
        signalWakePipe();
#endif
        if (worker_.joinable()) worker_.join();
#ifdef __linux__
        closeWakePipe();
#endif
        jitterBuf_.clear();
    }

    // Controls from plugin (lock-free, instant wake-up via self-pipe on Linux)
    void setEnabled(bool en)    { consent_.listen(en); wakeWorker(); }
    void setEnabledFromButton(bool en)
    {
        if (en) powerOffNotice_.store(false);
        if (running_.load()) consent_.button(en);
        else consent_.listen(en);
        wakeWorker();
    }
    void setPairMode(bool pair) { consent_.requestPair(pair); wakeWorker(); }
    bool pairRequested() const  { return consent_.pairing(); }
    bool takePowerOffNotice()   { return powerOffNotice_.exchange(false); }
    void triggerPlayPause()     { cmdPlayPause_.fetch_add(1, std::memory_order_relaxed); wakeWorker(); }
    void triggerPlay()          { cmdPlay_.fetch_add(1, std::memory_order_relaxed); wakeWorker(); }
    void triggerPause()         { cmdPause_.fetch_add(1, std::memory_order_relaxed); wakeWorker(); }
    void triggerNextTrack()     { cmdNext_.fetch_add(1, std::memory_order_relaxed); wakeWorker(); }
    void triggerPrevTrack()     { cmdPrev_.fetch_add(1, std::memory_order_relaxed); wakeWorker(); }

    // Audio thread interface (strictly lock-free & allocation-free!)
    bool popFrame(float& l, float& r) { return jitterBuf_.pop(l, r); }
    size_t bufferedFrames() const { return jitterBuf_.availableRead(); }
    bool isStreaming() const { return streaming_.load(std::memory_order_relaxed); }
    bool isConnected() const { return connected_.load(std::memory_order_relaxed); }
    uint32_t trackChangeSeq() const { return trackChangeSeq_.load(std::memory_order_relaxed); }
    mpc::dsp::BtAudioStats audioStats() const { return jitterBuf_.stats(hostSampleRate_.load(std::memory_order_relaxed)); }

    int btState() const
    {
        if (!consent_.listening()) return 0;
        if (streaming_.load(std::memory_order_relaxed)) return 3;
        if (connected_.load(std::memory_order_relaxed)) return 2;
        if (pairActive_.load(std::memory_order_relaxed)) return 1;
        return 0;
    }

    int phoneVolumeRaw() const { return transportVolume_.load(std::memory_order_relaxed); }

    int phoneVolumePercent() const
    {
        if (!connected_.load(std::memory_order_relaxed) && !streaming_.load(std::memory_order_relaxed))
            return -1;
        int v = transportVolume_.load(std::memory_order_relaxed);
        int pct = (int)std::lround((double)v * 100.0 / 127.0);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        return pct;
    }

    float phoneVolumeGain() const
    {
        int v = transportVolume_.load(std::memory_order_relaxed);
        if (v <= 0) return 0.0f;
        if (v >= 127) return 1.0f;
        float x = (float)v / 127.0f;
        return x * x * std::sqrt(x); // smooth perceptual taper (~-45 dB .. 0 dB) matching iOS volume slider
    }

    // UI thread status text & last known AVRCP track title (never call from process()!)
    std::string statusText() const
    {
        std::lock_guard<std::mutex> lk(statusMu_);
        return statusText_;
    }

    std::string trackTitle() const
    {
        std::lock_guard<std::mutex> lk(statusMu_);
        return cachedTrackTitle_;
    }

    std::string trackArtist() const
    {
        std::lock_guard<std::mutex> lk(statusMu_);
        return artistText_;
    }

private:
    void wakeWorker()
    {
#ifdef __linux__
        signalWakePipe();
#endif
    }

    void setStatus(const std::string& s, const std::string& title = {},
                   const std::string& artist = {}, const std::string& devName = {},
                   const std::string& hint = {})
    {
        std::lock_guard<std::mutex> lk(statusMu_);
        statusText_ = s;
        if (!title.empty())
            cachedTrackTitle_ = title;
        if (streaming_.load(std::memory_order_relaxed))
        {
            std::string sub;
            if (!artist.empty())
                sub = artist;
            else if (!title.empty() && !devName.empty())
                sub = devName;
            if (sub.size() > 31) sub.resize(31);
            artistText_ = sub;
        }
        else
        {
            artistText_ = hint;
        }
    }

    void syncAtomicsAndDisplay()
    {
#if defined(__linux__) || defined(BTS_TEST_BLUEZ)
        connected_.store(arb_.isConnected(), std::memory_order_relaxed);
        streaming_.store(arb_.isStreaming(), std::memory_order_relaxed);
        transportVolume_.store(arb_.activeVolume(), std::memory_order_relaxed);
        trackChangeSeq_.store(arb_.trackChangeSeq(), std::memory_order_relaxed);

        const std::string title   = arb_.activeTitle();
        const std::string artist  = arb_.activeArtist();
        const std::string devName = arb_.activeName();
        const std::string note    = !arb_.stageNote().empty() ? arb_.stageNote() : stageNote_;
        const int connCount       = arb_.connectedCount();

        if (!consent_.listening() || powerOffNotice_.load() || (adapterConnected_ && !lease_.powered()))
        {
            setStatus("BLUETOOTH OFF", {}, {}, {}, "TAP BLUETOOTH TO ENABLE");
            return;
        }
        if (!lastError_.empty() && !arb_.isStreaming())
        {
            setStatus(lastError_, title, artist, devName);
            return;
        }
        if (!adapterConnected_) { setStatus("NO BLUETOOTH ON THIS MPC"); return; }
        if (arb_.isStreaming())
        {
            if (!title.empty())
            {
                std::string t = title;
                if (t.size() > 31) t.resize(31);
                setStatus(t, title, artist, devName);
            }
            else if (!devName.empty())
            {
                std::string n = devName;
                if (n.size() > 31) n.resize(31);
                setStatus(n, title, artist, devName);
            }
            else
            {
                setStatus("Playing", title, artist, devName);
            }
            return;
        }
        if (!note.empty())
        {
            setStatus(note, title, artist, devName);
            return;
        }
        if (pairActive_.load(std::memory_order_relaxed))
        {
            std::string lbl = "Pair:";
            lbl += lease_.current.alias.empty() ? "MPC" : lease_.current.alias;
            if (lbl.size() > 24) lbl.resize(24);
            setStatus(lbl, title, artist, devName);
            return;
        }
        if (arb_.isConnected())
        {
            std::string n = devName.empty() ? "Connected" : devName;
            if (connCount > 1)
            {
                std::string suffix = " (+" + std::to_string(connCount - 1) + ")";
                size_t maxBase = (31 > suffix.size()) ? (31 - suffix.size()) : 0;
                if (n.size() > maxBase) n.resize(maxBase);
                n += suffix;
            }
            else if (n.size() > 31)
            {
                n.resize(31);
            }
            setStatus(n, title, artist, devName);
            return;
        }
        setStatus("Ready");
#endif
    }

#if defined(__linux__) || defined(BTS_TEST_BLUEZ)
    static constexpr const char* kA2dpSinkUuid = "0000110b-0000-1000-8000-00805f9b34fb";
    static constexpr int kMaxEndpoints = 3; // 3 SBC Sink SEPs -> up to 3 simultaneous connected devices

    static int64_t monotonicMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static std::string devicePrefixOf(const std::string& objPath)
    {
        size_t pos = objPath.find("/dev_");
        if (pos == std::string::npos) return {};
        size_t nextSlash = objPath.find('/', pos + 1);
        return (nextSlash == std::string::npos) ? objPath : objPath.substr(0, nextSlash);
    }

    static std::string shortDBusError(const std::string& err)
    {
        if (err.empty()) return "Fail";
        size_t dot = err.rfind('.');
        std::string s = (dot != std::string::npos) ? err.substr(dot + 1) : err;
        if (s.size() > 9) s.resize(9);
        return s;
    }

    void openWakePipe()
    {
        if (wakePipe_[0] >= 0) return;
        if (::pipe(wakePipe_) == 0)
        {
            for (int i = 0; i < 2; ++i)
            {
                int fl = ::fcntl(wakePipe_[i], F_GETFL, 0);
                if (fl >= 0) ::fcntl(wakePipe_[i], F_SETFL, fl | O_NONBLOCK);
                int fdFl = ::fcntl(wakePipe_[i], F_GETFD, 0);
                if (fdFl >= 0) ::fcntl(wakePipe_[i], F_SETFD, fdFl | FD_CLOEXEC);
            }
        }
    }

    void signalWakePipe()
    {
        int wfd = wakePipe_[1];
        if (wfd >= 0)
        {
            uint8_t b = 1;
            ssize_t ignored = ::write(wfd, &b, 1);
            (void)ignored;
        }
    }

    void drainWakePipe()
    {
        if (wakePipe_[0] < 0) return;
        uint8_t tmp[32];
        while (::read(wakePipe_[0], tmp, sizeof(tmp)) > 0) {}
    }

    void closeWakePipe()
    {
        for (int i = 0; i < 2; ++i)
        {
            if (wakePipe_[i] >= 0) { ::close(wakePipe_[i]); wakePipe_[i] = -1; }
        }
    }

    void waitForControl(int ms)
    {
        struct pollfd pfd{wakePipe_[0], POLLIN, 0};
        if (::poll(&pfd, 1, wakePipe_[0] < 0 ? std::min(ms, 250) : ms) > 0)
            drainWakePipe();
    }

    void runLoop()
    {
        int64_t retryAt = 0;
        int retryDelayMs = 2000;
        bool lastEnabled = true;
        uint32_t seenPlayPause = cmdPlayPause_.load(std::memory_order_relaxed);
        uint32_t seenPlay = cmdPlay_.load(std::memory_order_relaxed);
        uint32_t seenPause = cmdPause_.load(std::memory_order_relaxed);
        uint32_t seenNext = cmdNext_.load(std::memory_order_relaxed);
        uint32_t seenPrev = cmdPrev_.load(std::memory_order_relaxed);
        int64_t lastTickMs = 0;

        while (!stopRequested_.load(std::memory_order_acquire))
        {
            bool en = consent_.listening();
            if (!en)
            {
                if (lastEnabled)
                {
                    teardownBluez();
                    lastEnabled = false;
                    retryAt = 0;
                    syncAtomicsAndDisplay();
                }
                waitForControl(1000);
                continue;
            }
            lastEnabled = true;

            dbus_.dispatchBuffered([this](DBusMessage& m) { handleDBusMessage(m); });
            if (restartRequested_ || (adapterConnected_ && !dbus_.isConnected()))
            {
                teardownBluez();
                syncAtomicsAndDisplay();
                retryAt = monotonicMs() + 1000;
                continue;
            }

            const bool powerRequest = consent_.takePowerRequest();
            if (powerRequest)
            {
                // A very fast OFF/ON can arrive before the worker observes OFF.
                if (dbus_.isConnected()) teardownBluez();
                retryAt = 0;
                powerOffNotice_.store(false);
            }
            if (!dbus_.isConnected())
            {
                const auto wait = retryAt - monotonicMs();
                if (wait > 0)
                {
                    waitForControl((int)wait);
                    continue;
                }
                if (!setupBluez(powerRequest))
                {
                    teardownBluez();
                    syncAtomicsAndDisplay();
                    retryAt = monotonicMs() + retryDelayMs;
                    retryDelayMs = std::min(30000, retryDelayMs * 2);
                    continue;
                }
                retryDelayMs = 2000;
                syncAtomicsAndDisplay();
                continue;
            }

            const int64_t now = monotonicMs();

            // 1. No adapter writes from the transport arbitrator or its keepalive.
            if (consent_.pairing() != pairActive_.load())
            {
                stageNote_.clear();
                if (consent_.pairing()) beginPairing();
                else endPairing();
                syncAtomicsAndDisplay();
                continue;
            }

            // 2. Apply User AVRCP transport commands (instant wakeup via self-pipe!)
            uint32_t pp = cmdPlayPause_.load(std::memory_order_relaxed);
            if (pp != seenPlayPause) { seenPlayPause = pp; arb_.onUserAvrcp(mpc::dsp::BtUserAvrcpCmd::PlayPause, now, pendingActions_); }
            uint32_t pl = cmdPlay_.load(std::memory_order_relaxed);
            if (pl != seenPlay) { seenPlay = pl; arb_.onUserAvrcp(mpc::dsp::BtUserAvrcpCmd::Play, now, pendingActions_); }
            uint32_t pa = cmdPause_.load(std::memory_order_relaxed);
            if (pa != seenPause) { seenPause = pa; arb_.onUserAvrcp(mpc::dsp::BtUserAvrcpCmd::Pause, now, pendingActions_); }
            uint32_t nx = cmdNext_.load(std::memory_order_relaxed);
            if (nx != seenNext) { seenNext = nx; arb_.onUserAvrcp(mpc::dsp::BtUserAvrcpCmd::Next, now, pendingActions_); }
            uint32_t pv = cmdPrev_.load(std::memory_order_relaxed);
            if (pv != seenPrev) { seenPrev = pv; arb_.onUserAvrcp(mpc::dsp::BtUserAvrcpCmd::Previous, now, pendingActions_); }

            // 3. Immediate due acquire + periodic arbitrator watchdog (~100 ms resolution)
            arb_.drainDueAcquire(now, pendingActions_);
            if (now - lastTickMs >= 100)
            {
                lastTickMs = now;
                arb_.onTick(now, pendingActions_);
            }

            // 4. Execute queued BlueZ actions (strictly outside D-Bus parse callbacks!)
            arb_.drainDueAcquire(monotonicMs(), pendingActions_);
            if (!pendingActions_.empty())
            {
                executePendingActions();
                syncAtomicsAndDisplay();
            }

            // 5. Poll D-Bus + A2DP transport FD + self-pipe together
            struct pollfd pfds[3]{};
            int nfds = 0;
            pfds[nfds].fd = dbus_.fd();
            pfds[nfds].events = POLLIN;
            ++nfds;

            int transportIdx = -1;
            if (transportFd_ >= 0)
            {
                transportIdx = nfds;
                pfds[nfds].fd = transportFd_;
                pfds[nfds].events = POLLIN;
                ++nfds;
            }

            int wakeIdx = -1;
            if (wakePipe_[0] >= 0)
            {
                wakeIdx = nfds;
                pfds[nfds].fd = wakePipe_[0];
                pfds[nfds].events = POLLIN;
                ++nfds;
            }

            int r = ::poll(pfds, (nfds_t)nfds, 20);
            if (r < 0)
            {
                if (errno == EINTR) continue;
                restartRequested_ = true;
                continue;
            }

            if (r > 0)
            {
                if (wakeIdx >= 0 && (pfds[wakeIdx].revents & POLLIN))
                    drainWakePipe();

                if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
                {
                    restartRequested_ = true;
                    continue;
                }
                if (pfds[0].revents & POLLIN)
                {
                    if (!dbus_.pumpIncoming([this](DBusMessage& m) { handleDBusMessage(m); }))
                    {
                        restartRequested_ = true;
                        continue;
                    }
                }
                if (restartRequested_) continue;
                if (transportIdx >= 0)
                {
                    if (pfds[transportIdx].revents & (POLLERR | POLLHUP | POLLNVAL))
                    {
                        arb_.onTransportHangup(monotonicMs(), pendingActions_);
                    }
                    else if (pfds[transportIdx].revents & POLLIN)
                    {
                        readAndDecodeAudio();
                    }
                }
            }

            arb_.drainDueAcquire(monotonicMs(), pendingActions_);
            if (!pendingActions_.empty())
            {
                executePendingActions();
                syncAtomicsAndDisplay();
            }
        }

        teardownBluez();
    }

    // Execute queued BtActions cleanly on the worker thread
    void executePendingActions()
    {
        // Move to local vector so any re-entrant D-Bus signals append cleanly to pendingActions_
        for (int guard = 0; guard < 4 && !pendingActions_.empty() && dbus_.isConnected(); ++guard)
        {
            std::vector<mpc::dsp::BtAction> batch;
            batch.swap(pendingActions_);
            for (const auto& act : batch)
            {
                if (!dbus_.isConnected() && act.type != mpc::dsp::BtActionType::CloseLocalFd)
                    break;
                executeOneAction(act);
            }
        }
    }

    void executeOneAction(const mpc::dsp::BtAction& act)
    {
        switch (act.type)
        {
            // The shared engine's legacy pairing policy changes global settings
            // on startup and trusts every connected device, including MIDI.
            // Only our explicit adapter lease may perform pairing operations.
            case mpc::dsp::BtActionType::SetAdapterBool:
            case mpc::dsp::BtActionType::SetAdapterU32:
            case mpc::dsp::BtActionType::SetAdapterAlias:
            case mpc::dsp::BtActionType::RegisterAgent:
            case mpc::dsp::BtActionType::UnregisterAgent:
            case mpc::dsp::BtActionType::SetDeviceTrusted:
                break;
            case mpc::dsp::BtActionType::CloseLocalFd:
                closeLocalFd();
                break;

            case mpc::dsp::BtActionType::ReleaseTransport:
                if (ownedTransports_.count(act.path))
                    dbus_.sendMethodCall(bluezOwner_, act.path, "org.bluez.MediaTransport1",
                                         "Release", "", {}, true); // fire-and-forget NO_REPLY_EXPECTED
                break;

            case mpc::dsp::BtActionType::TryAcquireTransport:
                doAcquireTransport(act.path, true);
                break;

            case mpc::dsp::BtActionType::AcquireTransport:
                doAcquireTransport(act.path, false);
                break;

            case mpc::dsp::BtActionType::SendAvrcpPlayer:
                if (ownsAudio(devicePrefixOf(act.path)) && !act.key.empty())
                    dbus_.sendMethodCall(bluezOwner_, act.path, "org.bluez.MediaPlayer1",
                                         act.key, "", {}, true); // fire-and-forget
                break;

            case mpc::dsp::BtActionType::SendAvrcpControl:
                if (ownsAudio(act.path) && !act.key.empty())
                    dbus_.sendMethodCall(bluezOwner_, act.path, "org.bluez.MediaControl1",
                                         act.key, "", {}, true); // macOS AVRCP passthrough fallback
                break;

            case mpc::dsp::BtActionType::QueryTransportState:
            {
                std::string liveSt = queryTransportState(act.path);
                if (!liveSt.empty())
                    arb_.onQueriedTransportState(act.key, act.path, liveSt, monotonicMs(), pendingActions_);
                break;
            }
            case mpc::dsp::BtActionType::QueryTransportVolume:
                queryTransportVolume(act.path);
                break;

            case mpc::dsp::BtActionType::ReportTransportDelay:
                reportTransportDelay(act.path);
                break;
        }
    }

    bool registerEndpoint()
    {
        if (endpointRegistered_) return true;
        const auto& adapterPath = lease_.current.path;
        if (adapterPath.empty() || !dbus_.isConnected()) return false;
        auto cb = [this](DBusMessage& m) { handleDBusMessage(m); };

        registeredEndpoints_.clear();
        for (int i = 0; i < kMaxEndpoints; ++i)
        {
            if (stopRequested_ || restartRequested_ || !consent_.listening()) break;
            std::string epPath = (i == 0) ? endpointPath_ : (endpointPath_ + "_" + std::to_string(i));
            DBusWriter w;
            w.writeObjPath(epPath);
            auto props = w.beginArray(8);
            w.writeDictString("UUID", kA2dpSinkUuid);
            w.writeDictByte("Codec", 0x00); // SBC
            w.writeDictBool("DelayReporting", true);
            w.writeDictByteArray("Capabilities", { 0xFF, 0xFF, 2, 53 });
            w.endArray(props);

            DBusMessage epReply;
            bool ok = dbus_.call(bluezOwner_, adapterPath, "org.bluez.Media1",
                                 "RegisterEndpoint", "oa{sv}", w.buf, epReply, 1000, cb);
            if (!ok && !epReply.errorName.empty() && !restartRequested_ && !stopRequested_)
            {
                // Fallback for older BlueZ builds that reject DelayReporting property in RegisterEndpoint
                DBusWriter w2;
                w2.writeObjPath(epPath);
                auto p2 = w2.beginArray(8);
                w2.writeDictString("UUID", kA2dpSinkUuid);
                w2.writeDictByte("Codec", 0x00);
                w2.writeDictByteArray("Capabilities", { 0xFF, 0xFF, 2, 53 });
                w2.endArray(p2);
                ok = dbus_.call(bluezOwner_, adapterPath, "org.bluez.Media1",
                                "RegisterEndpoint", "oa{sv}", w2.buf, epReply, 1000, cb);
            }
            if (ok)
                registeredEndpoints_.push_back(epPath);
            else
            {
                if (i == 0) lastError_ = "EP:" + shortDBusError(epReply.errorName);
                break;
            }
        }
        endpointRegistered_ = !registeredEndpoints_.empty();
        return endpointRegistered_;
    }

    bool setupBluez(bool userPowerRequest)
    {
        lastError_.clear();
        stageNote_.clear();
        pendingActions_.clear();
        arb_.reset();

        if (!dbus_.connectSystemBus()) return false;

        auto cb = [this](DBusMessage& m) { handleDBusMessage(m); };
        if (!dbus_.addMatch("type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager'", cb)
            || !dbus_.addMatch("type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'", cb)
            || !dbus_.addMatch("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.bluez'", cb))
            return false;

        DBusMessage reply;
        if (!dbus_.call("org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
                        "GetManagedObjects", "", {}, reply, 1200, cb) || reply.sender.empty())
            return false;
        bluezOwner_ = reply.sender;
        lease_.observe(btFindAdapter(reply));
        if (lease_.current.path.empty()) return false;
        if (!lease_.current.powered)
        {
            lastError_ = "BT POWER UNKNOWN";
            return false;
        }
        adapterConnected_ = true;
        dbus_.dispatchBuffered(cb);
        if (!lease_.powered())
        {
            if (!userPowerRequest || !lease_.powerOn([this](const char* key, bool value) {
                    return setAdapterBoolProp(key, value);
                }))
            {
                powerOffNotice_.store(true);
                return true;
            }
            if (!refreshAdapter()) return false;
        }
        if (!lease_.powered() || restartRequested_) return false;
        if (!lease_.current.media)
        {
            lastError_ = "BT AUDIO UNAVAILABLE";
            return false;
        }
        parseManagedObjects(reply);
        if (!registerEndpoint()) return false;
        consent_.ready(true);
        return true;
    }

    bool refreshAdapter()
    {
        if (!adapterConnected_ || adapterGone_ || !dbus_.isConnected()) return false;
        auto cb = [this](DBusMessage& m) { handleDBusMessage(m); };
        DBusMessage reply;
        if (!dbus_.call(bluezOwner_, "/", "org.freedesktop.DBus.ObjectManager",
                        "GetManagedObjects", "", {}, reply, 750, cb) || adapterGone_)
            return false;
        auto next = btFindAdapter(reply, lease_.current.path);
        if (next.path.empty()) return false;
        next.inUse = next.inUse || !ownedTransports_.empty();
        lease_.observe(next);
        dbus_.dispatchBuffered(cb);
        return !adapterGone_;
    }

    bool agentCall(const char* method, bool registration = false)
    {
        if (bluezOwner_.empty() || !dbus_.isConnected()) return false;
        DBusWriter w;
        w.writeObjPath(agentPath_);
        if (registration) w.writeString("NoInputNoOutput");
        DBusMessage reply;
        return dbus_.call(bluezOwner_, "/org/bluez", "org.bluez.AgentManager1", method,
                          registration ? "os" : "o", w.buf, reply, 600,
                          [this](DBusMessage& m) { handleDBusMessage(m); });
    }

    bool canPair() const
    {
        return consent_.pairing() && !stopRequested_ && !restartRequested_ &&
               endpointRegistered_ && lease_.powered();
    }

    void beginPairing()
    {
        lastError_.clear();
        if (refreshAdapter() && canPair())
        {
            agentRegistered_ = agentCall("RegisterAgent", true);
            if (agentRegistered_ && canPair() && agentCall("RequestDefaultAgent") &&
                canPair() && lease_.startPairing([this](const char* key, bool value) {
                    return canPair() && setAdapterBoolProp(key, value);
                }) && canPair())
            {
                pairActive_.store(true);
                return;
            }
        }
        if (consent_.pairing()) lastError_ = "PAIR MODE UNAVAILABLE";
        consent_.requestPair(false);
        endPairing();
    }

    void endPairing()
    {
        pairActive_.store(false);
        if (agentRegistered_)
        {
            if (!agentCall("UnregisterAgent")) restartRequested_ = true;
            agentRegistered_ = false;
        }
        // Never apply stale settings to a replacement adapter or daemon. A
        // live phone or MIDI connection takes priority over restoring power.
        if (lease_.changed() && !adapterGone_)
        {
            if (!refreshAdapter() || !lease_.restore([this](const char* key, bool value) {
                    return setAdapterBoolProp(key, value);
                }))
                lastError_ = "CHECK BLUETOOTH SETTINGS";
            if (!lease_.powered() && consent_.listening()) powerOffNotice_.store(true);
        }
    }

    void teardownBluez()
    {
        consent_.cancel();
        std::vector<mpc::dsp::BtAction> cleanup;
        arb_.onTeardown(monotonicMs(), cleanup);
        pendingActions_.clear();
        for (const auto& act : cleanup)
            if (!adapterGone_) executeOneAction(act);
        closeLocalFd();
        endPairing();
        if (dbus_.isConnected())
        {
            auto cb = [this](DBusMessage& m) { handleDBusMessage(m); };
            // Release callbacks can arrive during UnregisterEndpoint.
            std::vector<std::string> endpoints;
            endpoints.swap(registeredEndpoints_);
            for (const auto& epPath : endpoints)
            {
                if (adapterGone_ || !dbus_.isConnected()) break;
                DBusWriter w;
                w.writeObjPath(epPath);
                DBusMessage r;
                dbus_.call(bluezOwner_, lease_.current.path, "org.bluez.Media1",
                           "UnregisterEndpoint", "o", w.buf, r, 400, cb);
            }
            dbus_.disconnect();
        }
        arb_.reset();
        ownedTransports_.clear();
        registeredEndpoints_.clear();
        endpointRegistered_ = false;
        bluezOwner_.clear();
        lease_ = {};
        restartRequested_ = adapterGone_ = false;
        adapterConnected_ = false;
        connected_.store(false, std::memory_order_relaxed);
        streaming_.store(false, std::memory_order_relaxed);
        transportVolume_.store(127, std::memory_order_relaxed);
    }

    bool setAdapterBoolProp(const std::string& prop, bool val)
    {
        if (adapterGone_ || lease_.current.path.empty() || !dbus_.isConnected()) return false;
        if (val && (stopRequested_ || restartRequested_ || !consent_.listening())) return false;
        DBusWriter w;
        w.writeString("org.bluez.Adapter1");
        w.writeString(prop);
        w.writeSignature("b");
        w.writeBool(val);
        DBusMessage r;
        auto cb = [this](DBusMessage& m) { handleDBusMessage(m); };
        const bool ok = dbus_.call(bluezOwner_, lease_.current.path, "org.freedesktop.DBus.Properties",
                                   "Set", "ssv", w.buf, r, 800, cb);
        dbus_.dispatchBuffered(cb);
        return ok && !adapterGone_;
    }

    void parseManagedObjects(const DBusMessage& reply)
    {
        DBusReader r(reply.body.data(), reply.body.size(), reply.bigEndian);
        size_t objEnd = r.beginArray(8);
        while (r.pos() < objEnd && r.ok())
        {
            if (!r.align(8) || r.pos() >= objEnd) break;
            std::string objPath = r.readString();
            parseInterfacesDict(objPath, r);
        }
    }

    void parseInterfacesDict(const std::string& objPath, DBusReader& r)
    {
        size_t ifEnd = r.beginArray(8);
        while (r.pos() < ifEnd && r.ok())
        {
            if (!r.align(8) || r.pos() >= ifEnd) break;
            std::string iface = r.readString();
            parsePropertiesDict(objPath, iface, r);
        }
    }

    bool ownsAudio(const std::string& dev) const
    {
        for (const auto& transport : ownedTransports_)
            if (btChildOf(transport, dev)) return true;
        return false;
    }

    void forgetTransport(const std::string& path)
    {
        if (!ownedTransports_.erase(path)) return;
        auto dev = devicePrefixOf(path);
        const auto now = monotonicMs();
        arb_.onTransportRemoved(dev, path, now, pendingActions_);
        if (!ownsAudio(dev)) arb_.onDeviceConnected(dev, false, now, pendingActions_);
    }

    void forgetDevice(const std::string& dev)
    {
        for (auto it = ownedTransports_.begin(); it != ownedTransports_.end();)
        {
            if (btChildOf(*it, dev)) it = ownedTransports_.erase(it);
            else ++it;
        }
        arb_.onDeviceRemoved(dev, monotonicMs(), pendingActions_);
    }

    void parsePropertiesDict(const std::string& objPath, const std::string& iface, DBusReader& r)
    {
        const int64_t now = monotonicMs();
        // A BlueZ device connection alone need not be audio. Only a transport
        // configured on one of our own endpoints may trigger Acquire or AVRCP.
        if (!btChildOf(objPath, lease_.current.path) ||
            (iface == "org.bluez.MediaTransport1" && !ownedTransports_.count(objPath)))
        {
            r.skipType("a{sv}");
            return;
        }

        std::string devPath;
        if (iface == "org.bluez.Device1" || iface == "org.bluez.MediaControl1")
            devPath = objPath;
        else if (iface == "org.bluez.MediaTransport1" || iface == "org.bluez.MediaPlayer1")
            devPath = devicePrefixOf(objPath);

        if (iface == "org.bluez.MediaControl1" && !devPath.empty())
            arb_.onMediaControlPresent(devPath);
        if (iface == "org.bluez.MediaPlayer1" && !devPath.empty())
            arb_.onPlayerAdded(devPath, objPath);

        size_t propEnd = r.beginArray(8);
        while (r.pos() < propEnd && r.ok())
        {
            if (!r.align(8) || r.pos() >= propEnd) break;
            std::string key = r.readString();
            std::string vsig = r.readSignature();

            if (iface == "org.bluez.Device1" && !devPath.empty())
            {
                if (key == "Connected" && vsig == "b")
                {
                    // A MIDI connection can arrive between the cleanup snapshot
                    // and Set(Powered=false). Treat it as in use immediately.
                    if (r.readBool()) lease_.current.inUse = true;
                    else if (ownsAudio(devPath)) forgetDevice(devPath);
                    continue;
                }
                if ((key == "Alias" || key == "Name") && vsig == "s")
                {
                    arb_.onDeviceName(devPath, r.readString(), key == "Alias");
                    continue;
                }
            }
            else if (iface == "org.bluez.MediaTransport1" && !devPath.empty())
            {
                if (key == "State" && vsig == "s")
                {
                    arb_.onTransportState(devPath, objPath, r.readString(), now, pendingActions_);
                    continue;
                }
                if (key == "Volume" && vsig == "q")
                {
                    arb_.onTransportVolume(devPath, (int)r.readU16());
                    continue;
                }
            }
            else if (iface == "org.bluez.MediaPlayer1" && !devPath.empty())
            {
                if (key == "Status" && vsig == "s")
                {
                    arb_.onPlayerStatus(devPath, r.readString(), now, pendingActions_);
                    continue;
                }
                if (key == "Track" && vsig == "a{sv}")
                {
                    std::string title, artist;
                    size_t tEnd = r.beginArray(8);
                    while (r.pos() < tEnd && r.ok())
                    {
                        if (!r.align(8)) break;
                        std::string tk = r.readString();
                        std::string tsig = r.readSignature();
                        if (tk == "Title" && tsig == "s") title = r.readString();
                        else if (tk == "Artist" && tsig == "s") artist = r.readString();
                        else r.skipType(tsig, 0);
                    }
                    arb_.onPlayerTrack(devPath, title, artist);
                    continue;
                }
            }
            r.skipType(vsig, 0);
        }
    }

    void handleDBusMessage(DBusMessage& msg)
    {
        if (bluezOwner_.empty()) return;
        if (msg.type == kDBusTypeSignal && msg.sender == "org.freedesktop.DBus" &&
            msg.interfaceName == "org.freedesktop.DBus" && msg.member == "NameOwnerChanged")
        {
            DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
            if (r.readString() == "org.bluez" && r.readString() == bluezOwner_)
                restartRequested_ = adapterGone_ = true;
            return;
        }
        if (msg.sender != bluezOwner_) return;
        if (msg.type == kDBusTypeMethodCall)
        {
            if (msg.interfaceName == "org.bluez.MediaEndpoint1" && msg.path.rfind(endpointPath_, 0) == 0)
                handleEndpointCall(msg);
            else if (msg.interfaceName == "org.bluez.Agent1" && msg.path == agentPath_)
                handleAgentCall(msg);
            else if (msg.interfaceName == "org.freedesktop.DBus.Introspectable" && msg.member == "Introspect")
            {
                DBusWriter w;
                w.writeString("<node/>");
                dbus_.sendMethodReturn(msg.sender, msg.serial, "s", w.buf);
            }
            return;
        }

        if (msg.type == kDBusTypeSignal)
        {
            if (msg.interfaceName == "org.freedesktop.DBus.ObjectManager" && msg.member == "InterfacesAdded")
            {
                DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
                std::string objPath = r.readString();
                parseInterfacesDict(objPath, r);
                syncAtomicsAndDisplay();
            }
            else if (msg.interfaceName == "org.freedesktop.DBus.ObjectManager" && msg.member == "InterfacesRemoved")
            {
                DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
                std::string objPath = r.readString();
                bool remTransport = false, remPlayer = false, remDevice = false;
                size_t arrEnd = r.beginArray(4);
                while (r.pos() < arrEnd && r.ok())
                {
                    std::string iface = r.readString();
                    if (iface == "org.bluez.MediaTransport1") remTransport = true;
                    else if (iface == "org.bluez.MediaPlayer1") remPlayer = true;
                    else if (iface == "org.bluez.Device1") remDevice = true;
                    else if (objPath == lease_.current.path && iface == "org.bluez.Adapter1")
                        restartRequested_ = adapterGone_ = true;
                    else if (objPath == lease_.current.path && iface == "org.bluez.Media1")
                        restartRequested_ = true;
                }
                if (!btChildOf(objPath, lease_.current.path)) return;
                std::string devPath = devicePrefixOf(objPath);
                if (remTransport && !devPath.empty())
                    forgetTransport(objPath);
                if (remPlayer && !devPath.empty())
                    arb_.onPlayerRemoved(devPath, objPath);
                if (remDevice && !devPath.empty())
                    forgetDevice(devPath);
                syncAtomicsAndDisplay();
            }
            else if (msg.interfaceName == "org.freedesktop.DBus.Properties" && msg.member == "PropertiesChanged")
            {
                DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
                std::string iface = r.readString();
                if (msg.path == lease_.current.path && iface == "org.bluez.Adapter1")
                {
                    auto next = lease_.current;
                    if (!next.applyPropertiesChanged(r)) { restartRequested_ = true; return; }
                    const bool wasPowered = lease_.powered();
                    const bool visibilityLost = (lease_.current.discoverable.value_or(false) &&
                                                 !next.discoverable.value_or(false)) ||
                                                (lease_.current.pairable.value_or(false) &&
                                                 !next.pairable.value_or(false));
                    lease_.observe(next);
                    if (!next.powered || wasPowered != lease_.powered())
                    {
                        if (next.powered && consent_.listening()) powerOffNotice_.store(!*next.powered);
                        restartRequested_ = true;
                    }
                    if (visibilityLost) consent_.requestPair(false);
                }
                else parsePropertiesDict(msg.path, iface, r);
                syncAtomicsAndDisplay();
            }
        }
    }

    void handleEndpointCall(DBusMessage& msg)
    {
        if (msg.member == "SelectConfiguration")
        {
            DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
            std::vector<uint8_t> caps = r.readByteArray();
            std::vector<uint8_t> cfg = mpc::dsp::selectSbcConfiguration(caps, 44);
            DBusWriter w;
            w.writeByteArray(cfg);
            dbus_.sendMethodReturn(msg.sender, msg.serial, "ay", w.buf);
            if (!arb_.isStreaming() && !arb_.isConnected())
                stageNote_ = "A2DP:Select";
            syncAtomicsAndDisplay();
        }
        else if (msg.member == "SetConfiguration")
        {
            DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
            std::string tpath = r.readString();
            std::string devPath = devicePrefixOf(tpath);
            if (!btChildOf(devPath, lease_.current.path) || !btChildOf(tpath, devPath) || restartRequested_)
            {
                dbus_.sendError(msg.sender, msg.serial, "org.bluez.Error.Rejected");
                return;
            }
            ownedTransports_.insert(tpath);
            lease_.current.inUse = true;
            arb_.onTransportConfigured(devPath, tpath, "", monotonicMs(), pendingActions_);
            parsePropertiesDict(tpath, "org.bluez.MediaTransport1", r);
            dbus_.sendMethodReturn(msg.sender, msg.serial, "", {});
            stageNote_.clear();
            syncAtomicsAndDisplay();
        }
        else if (msg.member == "ClearConfiguration")
        {
            DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
            std::string tpath = r.readString();
            forgetTransport(tpath);
            dbus_.sendMethodReturn(msg.sender, msg.serial, "", {});
            stageNote_.clear();
            syncAtomicsAndDisplay();
        }
        else if (msg.member == "Release")
        {
            for (auto it = registeredEndpoints_.begin(); it != registeredEndpoints_.end(); ++it)
            {
                if (*it == msg.path) { registeredEndpoints_.erase(it); break; }
            }
            if (registeredEndpoints_.empty())
            {
                closeLocalFd();
                endpointRegistered_ = false;
                restartRequested_ = true;
                stageNote_.clear();
            }
            dbus_.sendMethodReturn(msg.sender, msg.serial, "", {});
            syncAtomicsAndDisplay();
        }
        else
        {
            dbus_.sendMethodReturn(msg.sender, msg.serial, "", {});
        }
    }

    void handleAgentCall(DBusMessage& msg)
    {
        if (msg.member == "Release" || msg.member == "Cancel")
        {
            if (msg.member == "Release")
            {
                agentRegistered_ = false;
                consent_.requestPair(false);
            }
            dbus_.sendMethodReturn(msg.sender, msg.serial, "", {});
            return;
        }
        DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
        const auto dev = r.readString();
        const bool supported = msg.member == "RequestConfirmation" || msg.member == "RequestAuthorization" ||
            msg.member == "DisplayPasskey" || msg.member == "DisplayPinCode" ||
            (msg.member == "AuthorizeService" && btAudioService(r.readString()));
        if (canPair() && agentRegistered_ && supported && r.ok() && btChildOf(dev, lease_.current.path))
            dbus_.sendMethodReturn(msg.sender, msg.serial, "", {});
        else
            dbus_.sendError(msg.sender, msg.serial, "org.bluez.Error.Rejected");
    }

    void doAcquireTransport(const std::string& tpath, bool useTryAcquire)
    {
        if (!ownedTransports_.count(tpath) || !dbus_.isConnected()) return;
        closeLocalFd();

        const char* method = useTryAcquire ? "TryAcquire" : "Acquire";
        DBusMessage reply;
        bool ok = dbus_.call(bluezOwner_, tpath, "org.bluez.MediaTransport1",
                             method, "", {}, reply, 1400,
                             [this](DBusMessage& m) { handleDBusMessage(m); });
        if (restartRequested_ || !ownedTransports_.count(tpath)) return;
        if (!ok)
        {
            arb_.onAcquireResult(tpath, false, shortDBusError(reply.errorName), useTryAcquire, monotonicMs(), pendingActions_);
            return;
        }
        int fd = reply.takeFd(0);
        if (fd < 0)
        {
            arb_.onAcquireResult(tpath, false, "NoFD", useTryAcquire, monotonicMs(), pendingActions_);
            return;
        }

        DBusReader r(reply.body.data(), reply.body.size(), reply.bigEndian);
        r.readU32(); // fd index (h)
        uint16_t readMtu = r.readU16();
        (void)r.readU16(); // writeMtu

        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int fdFl = ::fcntl(fd, F_GETFD, 0);
        if (fdFl >= 0) ::fcntl(fd, F_SETFD, fdFl | FD_CLOEXEC);
        int rcvBuf = 65536;
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

        transportFd_ = fd;
        readMtu_ = readMtu >= 64 ? readMtu : 1024;
        pktBuf_.resize((size_t)readMtu_ + 64);
        sbc_reset(&sbc_);
        rtpParser_.reset();
        plc_.reset();
        jitterBuf_.requestFlush();
        lastDecodedFrameSamples_ = 128;
        lastDecodedInRate_ = 44100;
        stageNote_.clear();

        arb_.onAcquireResult(tpath, true, "", useTryAcquire, monotonicMs(), pendingActions_);
    }

    std::string queryTransportState(const std::string& tpath)
    {
        if (!ownedTransports_.count(tpath) || !dbus_.isConnected()) return {};
        DBusWriter w;
        w.writeString("org.bluez.MediaTransport1");
        w.writeString("State");
        DBusMessage reply;
        if (!dbus_.call(bluezOwner_, tpath, "org.freedesktop.DBus.Properties",
                        "Get", "ss", w.buf, reply, 280,
                        [this](DBusMessage& m) { handleDBusMessage(m); }))
            return {};
        DBusReader r(reply.body.data(), reply.body.size(), reply.bigEndian);
        std::string vsig = r.readSignature();
        if (vsig == "s" && r.ok() && ownedTransports_.count(tpath))
            return r.readString();
        return {};
    }

    void queryTransportVolume(const std::string& tpath)
    {
        if (!ownedTransports_.count(tpath) || !dbus_.isConnected()) return;
        DBusWriter w;
        w.writeString("org.bluez.MediaTransport1");
        w.writeString("Volume");
        DBusMessage reply;
        if (dbus_.call(bluezOwner_, tpath, "org.freedesktop.DBus.Properties",
                       "Get", "ss", w.buf, reply, 220,
                       [this](DBusMessage& m) { handleDBusMessage(m); }))
        {
            DBusReader r(reply.body.data(), reply.body.size(), reply.bigEndian);
            std::string vsig = r.readSignature();
            if (vsig == "q" && r.ok())
            {
                std::string devPath = devicePrefixOf(tpath);
                if (!devPath.empty())
                    arb_.onTransportVolume(devPath, (int)r.readU16());
            }
        }
    }

    void reportTransportDelay(const std::string& tpath)
    {
        if (!ownedTransports_.count(tpath) || !dbus_.isConnected()) return;
        uint16_t delayTenthsMs = jitterBuf_.recommendedDelayTenthsMs();
        DBusWriter w;
        w.writeString("org.bluez.MediaTransport1");
        w.writeString("Delay");
        w.writeSignature("q");
        w.writeU16(delayTenthsMs);
        dbus_.sendMethodCall(bluezOwner_, tpath, "org.freedesktop.DBus.Properties",
                             "Set", "ssv", w.buf, true); // fire-and-forget NO_REPLY_EXPECTED
    }

    void closeLocalFd()
    {
        if (transportFd_ >= 0)
        {
            ::close(transportFd_);
            transportFd_ = -1;
        }
        jitterBuf_.requestFlush();
        rtpParser_.reset();
        plc_.reset();
    }

    void readAndDecodeAudio()
    {
        if (transportFd_ < 0) return;
        const int64_t now = monotonicMs();
        const double hostSr = hostSampleRate_.load(std::memory_order_relaxed);
        int16_t pcmL[SBC_MAX_SAMPLES];
        int16_t pcmR[SBC_MAX_SAMPLES];

        for (int tries = 0; tries < 32; ++tries)
        {
            ssize_t n = ::read(transportFd_, pktBuf_.data(), pktBuf_.size());
            if (n <= 0)
            {
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                    break;
                arb_.onTransportHangup(now, pendingActions_);
                return;
            }

            auto pkt = rtpParser_.parse(pktBuf_.data(), (size_t)n);
            if (pkt.duplicateOrOld || pkt.incompleteFragment)
                continue;

            // Conceal brief RTP packet-loss gaps smoothly instead of dropping into hard clicks!
            if (pkt.lostPackets > 0)
            {
                int concealPkts = std::min(pkt.lostPackets, 4);
                int concealedTotal = 0;
                for (int c = 0; c < concealPkts; ++c)
                {
                    int nf = std::max(64, std::min((int)SBC_MAX_SAMPLES, lastDecodedFrameSamples_));
                    if (plc_.conceal(pcmL, pcmR, nf))
                    {
                        jitterBuf_.pushBlock(pcmL, pcmR, nf, (double)lastDecodedInRate_, hostSr);
                        concealedTotal += nf;
                    }
                }
                jitterBuf_.notePacketLoss(pkt.lostPackets, concealedTotal);
            }

            if (!pkt.valid || !pkt.payload || pkt.payloadLen < SBC_HEADER_SIZE)
                continue;

            const uint8_t* p = pkt.payload;
            const size_t len = pkt.payloadLen;
            size_t off = 0;
            int packetSamples = 0;
            int packetInSr = lastDecodedInRate_;
            bool anyNonSilent = false;

            for (int f = 0; f < pkt.numFrames && off + SBC_HEADER_SIZE <= len; ++f)
            {
                // Resync to 0x9C syncword inside packet if a frame was damaged
                while (off + SBC_HEADER_SIZE <= len && p[off] != 0x9Cu)
                    ++off;
                if (off + SBC_HEADER_SIZE > len) break;

                struct sbc_frame frame{};
                if (sbc_probe(p + off, &frame) != 0)
                {
                    ++off;
                    continue;
                }
                unsigned fsize = sbc_get_frame_size(&frame);
                if (fsize == 0 || off + fsize > len) break;

                int dec = sbc_decode(&sbc_, p + off, fsize, &frame, pcmL, 1, pcmR, 1);
                off += fsize;
                if (dec != 0)
                {
                    // Conceal single damaged SBC frame seamlessly
                    int nf = std::max(64, std::min((int)SBC_MAX_SAMPLES, lastDecodedFrameSamples_));
                    if (plc_.conceal(pcmL, pcmR, nf))
                    {
                        jitterBuf_.pushBlock(pcmL, pcmR, nf, (double)lastDecodedInRate_, hostSr);
                        jitterBuf_.notePacketLoss(0, nf);
                    }
                    continue;
                }

                int nsamples = frame.nblocks * frame.nsubbands;
                if (nsamples <= 0 || nsamples > SBC_MAX_SAMPLES) continue;
                if (frame.mode == SBC_MODE_MONO)
                    std::memcpy(pcmR, pcmL, sizeof(int16_t) * (size_t)nsamples);

                plc_.onGoodFrame(pcmL, pcmR, nsamples);

                int peak = 0;
                for (int s = 0; s < nsamples; s += 4)
                {
                    int aL = pcmL[s] < 0 ? -(int)pcmL[s] : (int)pcmL[s];
                    int aR = pcmR[s] < 0 ? -(int)pcmR[s] : (int)pcmR[s];
                    if (aL > peak) peak = aL;
                    if (aR > peak) peak = aR;
                }
                if (peak > 64) anyNonSilent = true;

                int inSr = sbc_get_freq_hz(frame.freq);
                if (inSr >= 8000)
                {
                    packetInSr = inSr;
                    lastDecodedInRate_ = inSr;
                }
                lastDecodedFrameSamples_ = nsamples;
                jitterBuf_.noteBitpool((int)frame.bitpool);
                jitterBuf_.pushBlock(pcmL, pcmR, nsamples, (double)packetInSr, hostSr);
                packetSamples += nsamples;
            }

            if (packetSamples > 0)
            {
                jitterBuf_.notePacketArrival(now, packetSamples, (double)packetInSr, hostSr);
                bool wasStreaming = arb_.isStreaming();
                arb_.onAudioPacketDecoded(now, anyNonSilent);
                if (!wasStreaming)
                    syncAtomicsAndDisplay();
            }
        }
    }
#endif

#ifdef BTS_TEST_BLUEZ
    // Exercise the real worker callbacks with an in-memory bus, including on macOS.
    friend struct BtWorkerTest;
    FakeBluezBus dbus_;
#else
    DBusClient dbus_;
#endif
    sbc_t sbc_{};
    mpc::dsp::AdaptiveJitterBuffer jitterBuf_;
#if defined(__linux__) || defined(BTS_TEST_BLUEZ)
    mpc::dsp::RtpSbcParser rtpParser_;
    mpc::dsp::PacketLossConcealer plc_;
    mpc::dsp::BtMultipointArbitrator arb_;
    std::vector<mpc::dsp::BtAction> pendingActions_;
    std::vector<std::string> registeredEndpoints_;
    int wakePipe_[2]{ -1, -1 };
    int transportFd_ = -1;
    uint16_t readMtu_ = 1024;
    int lastDecodedFrameSamples_ = 128;
    int lastDecodedInRate_ = 44100;
    std::vector<uint8_t> pktBuf_;
    std::set<std::string> ownedTransports_;
    bool endpointRegistered_ = false;
    bool agentRegistered_ = false;
#endif

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    BtConsent consent_;
    std::atomic<bool> pairActive_{false};
    std::atomic<bool> powerOffNotice_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<int>  transportVolume_{127};
    std::atomic<uint32_t> trackChangeSeq_{0};
    std::atomic<double> hostSampleRate_{44100.0};

    std::atomic<uint32_t> cmdPlayPause_{0};
    std::atomic<uint32_t> cmdPlay_{0};
    std::atomic<uint32_t> cmdPause_{0};
    std::atomic<uint32_t> cmdNext_{0};
    std::atomic<uint32_t> cmdPrev_{0};

    std::string endpointPath_;
    std::string agentPath_;
#if defined(__linux__) || defined(BTS_TEST_BLUEZ)
    std::string bluezOwner_;
    BtAdapterLease lease_;
    bool adapterConnected_ = false;
    bool adapterGone_ = false;
    bool restartRequested_ = false;
    std::string lastError_;
    std::string stageNote_;
#endif

    mutable std::mutex statusMu_;
    std::string statusText_ = "Waiting";
    std::string artistText_;
    std::string cachedTrackTitle_;
};

} // namespace bts

#endif // BT_SAMPLER_BT_A2DP_H
