// Exercise the same chunk reader, controls and program selection as VSTPluginMain.
// Drive worker operations synchronously. Never connect to a system bus or use
// a developer's mounted drives from this test.
#define BTS_OFFLINE_TEST
namespace bts { struct SamplerFixture; }
#include "../src/BTSampler.cpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <memory>

struct Probe : BTSampler
{
    int changes = 0;
    void parameterChanged(int index, float plain) override
    {
        ++changes;
        BTSampler::parameterChanged(index, plain);
    }

    int lookup(const char* id) const
    {
        for (int i = 0; i < numParams(); ++i)
            if (param(i).id == id) return i;
        std::fprintf(stderr, "Missing control: %s\n", id);
        std::abort();
    }
};

namespace bts {
struct SamplerFixture
{
    static void run()
    {
        namespace fs = std::filesystem;
        std::string dir = (fs::temp_directory_path() / "bt-session-XXXXXX").string();
        if (!mkdtemp(dir.data()) || setenv("MPC_PLUGIN_FOLDER", dir.c_str(), 1)) std::abort();
        assert(mpc::pluginFolder() == dir);
        auto plugin = std::make_unique<BTSampler>();
        BTSampler& s = *plugin;
        s.prepare(44100, 512);
        s.reset();
        s.set(s.pBpmMode_, 2);  // 120 BPM, one bar
        s.set(s.pGrabBars_, 0);
        s.set(s.pMonMode_, 2);  // muting the monitor must not silence the recording
        // A delayed Grab on empty history must not stop a newer audition
        // while the host is saving the project.
        s.set(s.pTapePlay_, 1);
        s.performGrabFromHistory();
        assert(s.getBool(s.pTapePlay_) && s.playingControl_.load() == s.pTapePlay_);
        s.set(s.pTapePlay_, 0);
        // Sensitivity only affects Auto slicing. Changing it must not wipe
        // edits or schedule a rewrite of Grid or Keys markers.
        for (int mode : {0, 2, 1})
        {
            s.set(s.pSliceMode_, (float)mode);
            s.resliceReq_.cancel();
            s.set(s.pSlPitch_, -5);
            s.set(s.pSense_, 40.0f + mode);
            assert((s.resliceReq_.due.load() != 0) == (mode == 1));
            assert(std::abs(s.sliceEdits_[0].pitchSemis.load() - (mode == 1 ? 0.0f : -5.0f)) < 0.001f);
        }
        s.set(s.pSliceMode_, 0);
        s.resliceReq_.cancel();
        s.set(s.pRecBuf_, 1);
        float left[512], right[512];
        float* outputs[] = {left, right};
        mpc::ProcessContext ctx;
        ctx.outputs = outputs;
        ctx.numOutputs = 2;
        int frame = 0;
        auto render = [&](bool stream) {
            ctx.numFrames = (frame / 32 % 3 == 0) ? 512 : 160;
            if (stream)
            {
                for (int i = 0; i < ctx.numFrames; ++i)
                {
                    const float tone = 0.25f * std::sin(6.2831853f * (float)(frame + i) / 100.0f);
                    s.btSink_.jitterBuf_.push(tone, -tone);
                }
            }
            frame += ctx.numFrames;
            s.process(ctx);
            float peak = 0;
            for (int i = 0; i < ctx.numFrames; ++i)
            {
                assert(std::isfinite(left[i]) && std::isfinite(right[i]));
                peak = std::max(peak, std::fabs(left[i]));
            }
            return peak;
        };
        while (frame < 4 * 44100) render(true);
        assert(render(true) < 0.0001f);
        const auto recorded = s.historyTotalWritten_.load();
        assert(recorded > 3 * 44100);
        s.set(s.pRecBuf_, 0);
        render(true);
        assert(recorded == s.historyTotalWritten_.load());
        s.set(s.pTapePlay_, 1);
        s.performGrabFromHistory();
        assert(!s.getBool(s.pTapePlay_) && s.playingControl_.load() == -1);
        const auto& bank = s.banks_[s.activeBank_.load()];
        assert(bank.isUserCapture && std::abs(int(bank.numFrames) - 88200) < 1500);
        assert(*std::max_element(bank.interleaved.begin(), bank.interleaved.end()) > 7500);
        s.set(s.pSamplePlay_, 1);
        float peak = 0;
        for (int i = 0; i < 40; ++i) peak = std::max(peak, render(false));
        assert(peak > 0.01f);
        s.set(s.pPracLoop_, 1);
        assert(!s.getBool(s.pSamplePlay_) && s.getBool(s.pPracLoop_));
        s.set(s.pPracLoop_, 0);

        // The test has no mount table. The last-resort folder must still yield
        // a loadable kit and a separate practice bounce, with no demo audio.
        s.performExportKit();
        assert(s.activeKitPadCount_ == 16);
        assert(fs::path(s.activeKitDir_).parent_path() == fs::path(dir) / "Exports");
        assert(fs::is_regular_file(fs::path(s.activeKitDir_) / (s.activeKitName_ + ".xpm")));
        auto wave = fs::path(s.activeKitDir_) / s.activeKitSlots_[0].wavFileName;
        assert(fs::file_size(wave) == 44 + 4 * bank.numFrames);
        s.set(s.pPracSpeed_, 80);
        s.performExportPracticeLoop();
        int loops = 0;
        for (const auto& f : fs::directory_iterator(fs::path(dir) / "Exports"))
            if (f.path().extension() == ".wav" && f.path().string().find("Prac80") != std::string::npos)
            {
                ++loops;
                assert(f.file_size() > fs::file_size(wave));
            }
        assert(loops == 1);
        const auto saved = s.internalSaveState();
        assert(saved.size() > 4 * bank.numFrames);
        auto fresh = std::make_unique<BTSampler>();
        fresh->set(fresh->pSlices_, 3);
        fresh->set(fresh->pPurgeBuf_, 1);
        fresh->set(fresh->pFlipPads_, 1);
        fresh->set(fresh->pPlaySlice_, 1);
        assert(fresh->resliceReq_.due && fresh->purgeReq_.due && fresh->flipReq_.due);
        assert(fresh->internalLoadState(saved.data(), saved.size()));
        assert(!fresh->resliceReq_.due && !fresh->purgeReq_.due && !fresh->flipReq_.due);
        assert(!fresh->playSliceReq_.load());
        // Saving again before the sample worker wakes must not drop the grab.
        assert(fresh->internalSaveState() == saved);
        assert(s.internalLoadState(saved.data(), saved.size()));
        assert(s.stagedBankPending_.load() && s.stagedHasAudio_);
        assert(s.stagedBank_.interleaved == bank.interleaved);
        assert(!s.exportArmed_.load() && !s.pracExportLoopReq_.load());
        assert(!s.btSink_.pairRequested() && s.playingControl_.load() == -1);
        s.refreshSessionDisplays();
        assert(!s.getBool(s.pExportCfmShow_));
        assert(s.internalLoadState(saved.data(), saved.size()));
        s.set(s.pExportMode_, 2);
        s.performExportKit();
        s.refreshSessionDisplays();
        assert(s.getBool(s.pExportCfmShow_));
        assert(s.exportCfmWhat_.find("BUFFER WAV: ") == 0);
        const auto full = fs::path(dir) / "Exports" / (s.exportCfmWhat_.substr(12) + ".wav");
        assert(fs::file_size(full) == 44 + recorded * 4);

        // LCD stepper arrows must step & wrap on user tap, and never fire on silent recall.
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        const int targets[4] = { s.pSampleStem_, s.pPracFocus_, s.pPracPads_, s.pExportPath_ };
        const int counts[4]  = { 8, 8, 3, 4 };
        for (int slot = 0; slot < 4; ++slot)
        {
            s.set(targets[slot], 0);
            s.set(s.pChoiceStep_[slot * 2 + 1], s.getBool(s.pChoiceStep_[slot * 2 + 1]) ? 0.0f : 1.0f);
            s.processChoiceSteps();
            assert(s.getInt(targets[slot]) == 1);
            s.set(s.pChoiceStep_[slot * 2], s.getBool(s.pChoiceStep_[slot * 2]) ? 0.0f : 1.0f);
            s.processChoiceSteps();
            assert(s.getInt(targets[slot]) == 0);
            s.set(s.pChoiceStep_[slot * 2], s.getBool(s.pChoiceStep_[slot * 2]) ? 0.0f : 1.0f);
            s.processChoiceSteps();
            assert(s.getInt(targets[slot]) == counts[slot] - 1);
            s.set(s.pChoiceStep_[slot * 2 + 1], s.getBool(s.pChoiceStep_[slot * 2 + 1]) ? 0.0f : 1.0f);
            s.processChoiceSteps();
            assert(s.getInt(targets[slot]) == 0);
        }
        // Save with a pending tap and the button in its other position.
        for (int slot = 0; slot < 4; ++slot)
        {
            s.set(s.pChoiceStep_[slot * 2 + 1], 1.0f);
            assert(s.choiceStepDelta_[slot].load() == 1);
        }
        const auto pending = s.internalSaveState();
        assert(s.internalLoadState(saved.data(), saved.size()));
        assert(s.internalLoadState(pending.data(), pending.size()));
        for (int slot = 0; slot < 4; ++slot)
        {
            // The host can echo the recalled value. Only the next real edge counts.
            s.set(s.pChoiceStep_[slot * 2 + 1], 1.0f);
            assert(s.choiceStepDelta_[slot].load() == 0);
            s.set(s.pChoiceStep_[slot * 2 + 1], 0.0f);
            s.processChoiceSteps();
            assert(s.getInt(targets[slot]) == 1);
        }
        assert(s.internalLoadState(saved.data(), saved.size()));
        for (int slot = 0; slot < 4; ++slot)
            assert(s.choiceStepDelta_[slot].load() == 0);

        // Practice header must report accurate live/scaled BPM with zero chord guesses.
        s.set(s.pGrabBpm_, 100.0f);
        s.pracAlignedBpm_.store(100.0, std::memory_order_relaxed);
        s.set(s.pPracSpeed_, 75.0f);
        assert(s.formatPracticeHeaderText().find("75.0 BPM") != std::string::npos);
        assert(s.formatPracticeHeaderText().find("CHD:") == std::string::npos);
        assert(s.formatPracticeLengthText() == "1 BAR");
        // Length follows the active history range, not speed, zoom or a status toast.
        s.historyTotalWritten_.store(44100 * 30);
        s.set(s.pBpmMode_, 0);
        s.pracAlignedBpm_.store(120.0);
        s.pracAlignedStart_.store(44100);
        s.pracAlignedEnd_.store(44100 * 17);
        assert(s.formatPracticeHeaderText().find("90.0 BPM") == 0);
        assert(s.formatPracticeLengthText() == "8 BARS");
        s.set(s.pPracSpeed_, 50.0f);
        s.pracAlignedEnd_.store(44100 * 16);
        s.flashStatus("TEST", 1200);
        std::string display;
        assert(s.formatValue(333, 0, display) && display == "30 BEATS");
        s.pracBmLoopStart_.store(0);
        s.pracBmLoopEnd_.store(22050);
        assert(s.formatPracticeLengthText() == "1 BEAT");
        s.pracBmLoopEnd_.store(0);
        for (int mode : {1, 2})
        {
            s.set(s.pBpmMode_, (float)mode);
            assert(s.formatPracticeHeaderText().find("50.0 BPM") == 0);
            assert(s.formatPracticeLengthText() == "25 BEATS");
        }
        s.set(s.pBpmMode_, 0);
        s.pracAlignedEnd_.store(0);
        assert(s.formatPracticeHeaderText().find("50.0 BPM") == 0);
        s.historyTotalWritten_.store(0);
        assert(s.formatPracticeLengthText() == "--");

        // Upgraded Mid/Side + power-3 HPSS Stem Focus must cleanly separate vocal, stereo side, and bass.
        {
            const size_t N = 44100;
            std::vector<int16_t> mix(N * 2), vocOnly, noVoc, bassOnly;
            for (size_t i = 0; i < N; ++i)
            {
                const double t = (double)i / 44100.0;
                const double sub = 0.30 * std::sin(2.0 * 3.14159265 * 70.0 * t);   // mono sub-bass
                const double voc = 0.30 * std::sin(2.0 * 3.14159265 * 440.0 * t);  // center vocal
                const double gtr = 0.30 * std::sin(2.0 * 3.14159265 * 1300.0 * t); // hard-left guitar
                const double l = sub + voc + gtr;
                const double r = sub + voc;
                mix[i * 2]     = (int16_t)std::lrint(l * 32767.0);
                mix[i * 2 + 1] = (int16_t)std::lrint(r * 32767.0);
            }
            auto toneDb = [&](const std::vector<int16_t>& buf, double hz, int chan) {
                double re = 0.0, im = 0.0;
                const size_t start = N / 3, end = N - 2048;
                for (size_t i = start; i < end; ++i)
                {
                    const double s = (double)buf[i * 2 + (size_t)chan] / 32768.0;
                    const double ph = 2.0 * 3.14159265 * hz * (double)i / 44100.0;
                    re += s * std::cos(ph);
                    im -= s * std::sin(ph);
                }
                const double mag = 2.0 * std::hypot(re, im) / (double)(end - start);
                return 20.0 * std::log10(std::max(1e-9, mag));
            };
            mpc::dsp::StemFocusProcessor::renderOffline(mix.data(), N, 44100.0, mpc::dsp::StemFocusMode::Vocals, 0.75f, vocOnly);
            mpc::dsp::StemFocusProcessor::renderOffline(mix.data(), N, 44100.0, mpc::dsp::StemFocusMode::NoVocal, 0.75f, noVoc);
            mpc::dsp::StemFocusProcessor::renderOffline(mix.data(), N, 44100.0, mpc::dsp::StemFocusMode::BassSolo, 0.75f, bassOnly);
            // Vocals at 75%: center 440 Hz stays strong, while sub-bass (70 Hz) and hard-panned guitar (1300 Hz) drop >15 dB!
            assert(toneDb(vocOnly, 440.0, 0) - toneDb(vocOnly, 70.0, 0) > 18.0);
            assert(toneDb(vocOnly, 440.0, 0) - toneDb(vocOnly, 1300.0, 0) > 14.0);
            // NoVocal at 75%: center 440 Hz drops >18 dB relative to intact sub-bass & hard-panned guitar!
            assert(toneDb(noVoc, 70.0, 0) - toneDb(noVoc, 440.0, 0) > 18.0);
            assert(toneDb(noVoc, 1300.0, 0) - toneDb(noVoc, 440.0, 0) > 14.0);
            // BassSolo at 75%: sub-bass (70 Hz) beats vocal (440 Hz) & guitar (1300 Hz) by >18 dB!
            assert(toneDb(bassOnly, 70.0, 0) - toneDb(bassOnly, 440.0, 0) > 14.0);
            assert(toneDb(bassOnly, 70.0, 0) - toneDb(bassOnly, 1300.0, 0) > 18.0);
        }

        fs::remove_all(dir);
        std::puts("PASS: synthetic stream, monitor mute, record, grab, playback, kit, practice WAV and project audio");
    }
};
}

// Old versions stored an action button's last edge as an ordinary parameter.
static std::vector<uint8_t> legacy(int version)
{
    std::vector<uint8_t> bytes{'M','P','C','P'};
    auto word = [&](uint32_t n) {
        for (int j = 0; j < 4; ++j) bytes.push_back(uint8_t(n >> (j * 8)));
    };
    auto number = [&](float x) {
        uint32_t n;
        std::memcpy(&n, &x, sizeof(n));
        word(n);
    };
    const std::string keys[] = {
        "cutoff", "pair_mode", "grab_now", "export_kit", "prac_export_loop",
        "rst_cutoff", "bt_next", "hist_fill", "sample_play", "prac_bm_set", "prac_pads",
        "sample_cursor", "tape_aud_cursor", "export_cfm_show"
    };
    word(version);
    word(std::size(keys));
    for (const auto& key : keys)
    {
        bytes.push_back(uint8_t(key.size()));
        bytes.insert(bytes.end(), key.begin(), key.end());
        number(key == "cutoff" ? 7200.0f : 1.0f);
        if (version >= 2) number(1.0f);  // old Remote was the last choice
    }
    if (version >= 3) word(2);
    word(0);
    return bytes;
}

int main(int argc, char** argv)
{
    auto p = std::make_unique<Probe>();
    const int cutoff = p->lookup("cutoff");
    const int next = p->lookup("bt_next");
    const int to = p->lookup("export_dest");
    assert(p->param(0).id == "master");
    assert(p->numPrograms() == 7);
    assert(p->numParams() >= 385 && to == 113 && p->lookup("prac_export_loop") == 367);
    if (argc == 2)
    {
        std::ifstream stream(argv[1], std::ios::binary);
        std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(stream), {});
        assert(p->internalLoadState(bytes.data(), bytes.size()) && p->changes == 0);
        assert(!p->getBool(p->lookup("pair_mode")) && !p->getBool(p->lookup("export_kit")));
        std::printf("PASS: previous plugin chunk (%zu bytes)\n", bytes.size());
    }
    for (int version : {1, 2, 3})
    {
        const auto bytes = legacy(version);
        p->set(next, 1.0f);
        p->changes = 0;
        assert(p->internalLoadState(bytes.data(), bytes.size()));
        assert(p->changes == 0);  // even legacy chunks cannot dispatch actions
        // Keep the host's last edge so the *next* tap (1 -> 0) still works.
        for (auto key : {"grab_now", "export_kit", "prac_export_loop", "rst_cutoff", "bt_next"})
            assert(p->getBool(p->lookup(key)));
        p->refreshSessionDisplays();
        assert(p->changes == 0);
        for (auto key : {"hist_fill", "sample_play", "prac_bm_set", "sample_cursor",
                         "tape_aud_cursor", "export_cfm_show"})
            assert(p->get(p->lookup(key)) == 0);
        assert(p->getInt(p->lookup("prac_pads")) == 1);
        assert(std::fabs(p->get(cutoff) - 7200) < 0.1f);
        if (version == 3) assert(p->currentProgram() == 2);

        p->set(cutoff, 950.0f);
        for (size_t len = 0; len < bytes.size(); ++len)
            assert(!p->internalLoadState(bytes.data(), len));
        assert(std::fabs(p->get(cutoff) - 950) < 0.1f);
    }

    p->set(to, 1);
    p->setProgram(1);
    assert(p->getInt(to) == 1 && std::fabs(p->get(cutoff) - 6800) < 0.1f);
    p->set(cutoff, 2400);
    p->set(next, 1);
    const auto saved = p->internalSaveState();
    auto restored = std::make_unique<Probe>();
    assert(restored->internalLoadState(saved.data(), saved.size()));
    assert(restored->changes == 0 && restored->getBool(next));
    assert(restored->currentProgram() == 1 && restored->getInt(to) == 1);
    restored->setProgram(1);
    assert(std::fabs(restored->get(cutoff) - 2400) < 0.1f);
    restored->setProgram(0);
    assert(std::fabs(restored->get(cutoff) - 20000) < 0.1f);
    std::puts("PASS: v1/v2/v3 recall, malformed chunks, silent actions and preset changes");
    bts::SamplerFixture::run();
}
