# BlueTape 3.4.0: architecture

[Diagram index and SVG previews](README.md) · [User workflows](user-workflows.md)

BlueTape is a VST2 instrument with MIDI input, two audio outputs and no host audio inputs. Bluetooth audio arrives through a separate receiver. [BTSampler.cpp](../src/BTSampler.cpp) connects the receiver, the rolling buffer, the sampler, Practice playback and the file writers. [TUI.json](../skins/TUI.json) and [Q-Links.json](../skins/Q-Links.json) define the six pages: **SPEAKER → CAPTURE → SAMPLE → SLICE → EXPORT → PRACTICE**.

<a id="09-stem-focus"></a>
## Stem Focus processing

[StemFocusProcessor](../src/dsp/stem_focus.h) modifies a stereo mix locally. It does not recover the original multitrack recording. `Full` bypasses the mask. The active processor uses a 1,024-point short-time Fourier transform (STFT) with a 256-sample hop. It reports 1,024 samples of latency, about 23 ms at 44.1 kHz, for this stage alone.

- `No Voc` attenuates centered energy, including high consonants. `Vocals` combines center similarity with harmonic weighting and a presence boost. Other centered instruments can be affected too.
- Harmonic/percussive source separation (HPSS) uses medians over 11 frames and 11 frequency bins. The cubed estimates produce soft harmonic and percussive weights for `Drums` and `No Drm` and inform the vocal and bass modes.
- `Drums` and `No Voc` compare changes in three frequency bands over two hops to distinguish drum hits from sustained hiss. `Drums` keeps a longer tail for the low end of a kick.
- `No Bass`, `Bass+` and `Bass+8v` use frequency weights for the bass range and, for emphasis, its attack. `Bass+8v` also requests a 12-semitone shift from the caller. The octave shift is separate from the mask.

`STEM AMT` on **SAMPLE** and `FOCUS AMT` on **PRACTICE** control separate masks. The processor smooths the center (Mid) and stereo difference (Side) gains independently in each frequency bin, then rebuilds left and right. Offline renders compensate for the STFT delay so the processed sample stays aligned with the original.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Stem Focus processing
    accDescr: A stereo spectral mask changes the balance of an existing mix, not the number of output stems.
    Input["Stereo input"] --> Bypass{"Full mix or<br/>mask bypassed?"}
    Bypass -- "Yes" --> Dry["Pass through"]
    Bypass -- "No" --> STFT["Stereo STFT<br/>1024 samples, 256-sample hop"]
    STFT --> Voc["No Voc / Vocals<br/>Stereo center and vocal range"]
    STFT --> Harm["Harmonic and percussive estimates<br/>11-frame and 11-bin medians"]
    Harm --> Vocal["Vocals: favor harmonic content"]
    Harm --> Bass["No Bass / Bass+ / Bass+8v<br/>Bass and attack weights"]
    Harm --> Beat["Drums / No Drm<br/>Favor percussion or harmonics"]
    Voc --> Mix
    Vocal --> Mix
    Bass --> Mix
    Beat --> Mix
    Mix["Apply amount and smooth the mask<br/>Set separate Mid and Side gains"]
    Mix --> Inverse["Inverse FFT and overlap-add"]
    Inverse --> Output["Stereo output"]
    Dry --> Output

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Mix hero;
```

<a id="10-data-flow-architecture"></a>
## Audio paths and file outputs

### Receiver and history

[bt_a2dp.h](../src/bt_a2dp.h) uses [D-Bus](../src/dbus_client.h) to discover a BlueZ adapter and register up to three SBC sink endpoints. The transport selector handles one active stream at a time. Endpoint count is not a guarantee of simultaneous device connections. [bt_audio_pipeline.h](../src/dsp/bt_audio_pipeline.h) handles RTP parsing, packet loss concealment, clock-drift correction and the adaptive jitter buffer. [libsbc](../src/libsbc/) decodes SBC frames.

[bt_adapter.h](../src/bt_adapter.h) separates listening from permission to request power. A live `BLUETOOTH` off-to-on transition grants one attempt. Project recall and retries do not renew it. A fresh `PAIR MODE` request needs a ready receiver. Pairing uses a temporary agent and only requests changes to known, disabled visibility and pairing flags. Cleanup checks the adapter again, tries to restore only changes it still owns and skips power restoration while the adapter is in use. The plugin does not rename the adapter, override discovery timeouts or mark devices trusted.

`process()` records incoming stereo frames before local monitor processing. Recording requires `REC BUFFER`, received frames and recent signal activity, with a hold of about 1.5 seconds. `prepare()` requests **4 minutes on 32-bit ARM or 10 minutes on 64-bit ARM** of interleaved 16-bit stereo history, retrying with 2 minutes if allocation fails. The history display reports actual capacity. The shared `FULL` / `1M` / `15S` view changes which frames are visible, not the capacity.

### Listening and rendering

- **SPEAKER** monitors live audio through Practice pitch and focus at source speed, three-band EQ, phone volume and monitor gain. **CAPTURE** auditions the selected history range directly. **PRACTICE** reads a valid bookmark range, otherwise the adjusted loop, otherwise the grab window. Loop playback uses [time stretch and pitch](../src/dsp/time_stretch.h) followed by Stem Focus. [Practice drums](../src/dsp/practice_drums.h) and sampler voices mix separately.
- **CAPTURE** copies up to 32 seconds into the sample bank. The worker keeps a source copy for re-rendering **SAMPLE** focus and builds the [slice table](../src/slicer.h). `GRID` and `KEYS` share boundaries; `AUTO` uses multiband onset detection. **SAMPLE** has a dedicated whole-bank audition voice. **SLICE** edits feed up to eight sampler voices. Local auditions, pads and the live feed meet at the stereo master and soft limiter.
- **EXPORT** reads the sample bank for `GRAB` or `PAD`. It applies enabled [offline sample FX](../src/sample_fx.h) to the bank with its current sample focus. A program stores combined sample and slice tuning as metadata; a standalone WAV renders only the global tuning. `FULL` instead streams available history straight to a WAV, in up to two spans around the wrap point.
- **PRACTICE → EXPORT LOOP** copies at most 90 seconds of source history. Unlike loop playback, the offline path applies Practice focus **before** speed and pitch processing. It writes one WAV without the live mix, pad performance or sample FX. The processed duration depends on speed.

[wav_export.h](../src/wav_export.h) resolves writable destinations and writes WAV and `.xpm` files. The external preference can fall back to internal storage. Both preferences can fall back to the plugin's `Exports` folder. The **EXPORT** receipt reports the result after writing. Practice loop export reports through a status message. See [file choices and pad assignments](user-workflows.md#07-export).

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Audio paths and file outputs
    accDescr: The live speaker, tape audition, practice loop and sampler feed the mix. Export reads source buffers, not the mix.
    BT["Bluetooth worker<br/>A2DP, SBC, loss concealment"] --> Queue["Adaptive jitter buffer"]
    Queue --> Live["Live pitch and focus<br/>Speaker EQ and monitor gain"]
    Queue -- "REC BUFFER" --> Ring["Rolling stereo history"]
    Ring --> Tape["CAPTURE audition"]
    Ring --> Loop["PRACTICE loop<br/>Stretch, pitch and focus"]
    Ring -- "GRAB" --> Bank["Sample bank<br/>SAMPLE focus and slice table"]
    Bank --> Voices["Sample audition and pads<br/>Tuning, FX and envelope"]
    Live --> Mix
    Tape --> Mix
    Loop --> Mix
    Voices --> Mix
    Drums["Practice drums"] --> Mix["MASTER and soft limiter<br/>Stereo output"]
    Ring -- "FULL" --> Raw["Buffer WAV"]
    Ring -- "EXPORT LOOP" --> Prac["Offline focus, speed and pitch<br/>Practice WAV"]
    Bank -- "GRAB or PAD" --> Program["Offline sample processing<br/>WAVs and optional .xpm"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Ring,Bank,Mix hero;
```

<a id="11-realtime-threading"></a>
## Thread ownership and project recall

The plugin starts a Bluetooth worker on the device and a sample worker. The host supplies the audio callback. Tempo analysis shares the sample worker with grabs, offline processing and export.

- **Bluetooth worker:** `BluetoothA2dpSink::runLoop()` handles BlueZ messages, transport changes, metadata and decoding. It feeds a 32,768-frame single-producer, single-consumer jitter queue. The audio callback pulls frames with `popFrame()`.
- **Audio callback:** `process()` uses fixed scratch buffers in chunks of up to 512 frames. It handles MIDI, history writes, playback and mixing. `AtomicSliceEdit` fields carry trim, pitch, level, reverse and loop values. Keep allocation, blocking locks, logging and file access out of this path.
- **Sample worker:** `sampleWorkerLoop()` services requests from the host and audio callback. It runs [tempo and downbeat analysis](../src/bpm_detector.h) with the [beat tracker](../src/dsp/beat_tracker.h), processes [bookmarks and remote commands](../src/dsp/practice_trainer.h), prepares banks and slice tables, updates displays and writes exports. Long renders can delay other work on this thread.
- **Handoff:** the worker prepares an inactive slot and publishes the active index atomically. The audio callback reports its bank through `audioSafeBank_`. Project recall stages a bank and slice table for worker application. Parameter automation and state restoration are distinct from a fresh button press.

### What a project keeps

`saveExtraState()` writes a `BTS4` chunk. `loadExtraState()` also recognizes `BTS1`, `BTS2` and `BTS3`. The chunk includes the slice table, pad mapping, per-slice edits, user-grabbed audio up to 32 seconds, the active kit manifest and selected bookmark metadata. The demo is generated rather than embedded.

**The rolling buffer is not serialized.** The bookmark records do not contain the original history offsets or loop audio. They cannot reconstruct the original sections on reload. The kit manifest references files on storage; it does not embed all exported WAVs. Keep the program and its audio files together, and export practice loops you want to preserve.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Thread ownership and project recall
    accDescr: The Bluetooth worker feeds the audio callback. A single sample worker handles analysis, bank changes and export.
    Host["Host and touchscreen<br/>Parameters and action requests"]
    Host --> BT["Bluetooth worker<br/>BlueZ, transport and decoding"]
    BT -- "Stereo queue" --> Audio["Audio callback<br/>Record, play voices and mix"]
    Host -- "Parameters and slice edits" --> Audio
    Host -- "Requests" --> Worker["Sample worker<br/>Analysis, grabs, slicing and renders"]
    State["Project recall<br/>Staged bank and slice table"] --> Worker
    Audio -- "Recorded frames" --> Ring["Rolling RAM history"]
    Ring --> Worker
    Worker -- "Publish active indices" --> Banks["Sample banks and slice tables"]
    Banks --> Audio
    Worker -- "Exports" --> Disk["WAV and .xpm files"]
    Worker -. "Display updates" .-> Host

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Audio,Worker hero;
```
