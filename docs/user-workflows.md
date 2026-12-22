# BlueTape 3.4.0: user workflows

[Diagram index and SVG previews](README.md) · [Architecture](architecture.md)

Use a compatible Bluetooth-equipped standalone MPC on MPC OS 3.10.1 or later. BlueTape adds the audio receiver, but the firmware has to expose the necessary Bluetooth services. In **Preferences → Enhancements (Beta)**, turn on **Enable Enhancements** and **External Plugin Support**. Load **External Plugins > BT Sampler** on an instrument track. Look for the BlueTape cassette. See the [installation guide](../README.md).

The six tabs are **SPEAKER → CAPTURE → SAMPLE → SLICE → EXPORT → PRACTICE**. You can switch tasks without stepping through all six.

<a id="00-end-to-end"></a>
## From Bluetooth to a kit or a loop

Start a track on your phone and check that **SPEAKER** shows `REC`. What you do next depends on what you want to keep:

- **A playable kit:** use **CAPTURE** to grab a phrase, **SAMPLE** to shape it and **SLICE** to refine each chop. On **EXPORT**, choose `GRAB` and `NEW KIT`.
- **The recording so far:** choose `FULL` on **EXPORT**. No grab is needed.
- **A slower backing track:** set a loop and speed on **PRACTICE**, then tap `EXPORT LOOP`. This makes a separate WAV without changing your grab.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: From Bluetooth to a kit or a loop
    accDescr: Record once, then grab a sample, save the buffer, or print a practice loop.
    S["SPEAKER: stream Bluetooth audio<br/>with REC BUFFER on"] --> R["Rolling RAM buffer"]
    R --> C["CAPTURE: audition and GRAB<br/>up to 32 seconds"]
    C --> A["SAMPLE: shape the whole grab"]
    A --> L["SLICE: edit individual chops"]
    L --> E["EXPORT: GRAB or PAD"]
    E --> K["Drum program and WAVs<br/>or WAVs only"]
    R --> F["EXPORT: FULL"]
    F --> W["One buffer WAV"]
    R --> P["PRACTICE: loop a section<br/>and set speed, pitch and focus"]
    P --> X["EXPORT LOOP"]
    X --> B["One practice WAV"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class K,W,B hero;
```

<a id="01-connect-device"></a>
## Connect a source on SPEAKER

The plugin can listen when the MPC's Bluetooth adapter is already powered. Loading a project does not grant permission to power it on or open pairing. If the display says `BLUETOOTH OFF`, tap `BLUETOOTH` to enable it. Switching from off to on requests power for one connection attempt. Wait for `Ready` or a connection before proceeding.

For a **previously paired device**, select the MPC as the device's audio output. For a **new device**, turn on `PAIR MODE` and look for the MPC's existing Bluetooth name. Complete any prompts on the source device, then switch `PAIR MODE` off. While active, the plugin can accept supported pairing requests without a second prompt on the MPC, so enable it only while pairing.

Discovery can expire. If it does, start `PAIR MODE` again. Ending pairing releases the plugin's pairing agent and attempts to restore only the settings it changed. It does not force the MPC to become invisible or power down an adapter with an active connection.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Connect a source on SPEAKER
    accDescr: Listening, requesting adapter power and pairing are separate actions.
    Start["Open SPEAKER"] --> Radio{"BLUETOOTH on?"}
    Radio -- "No" --> Power["Tap BLUETOOTH to enable"]
    Power --> Check{"Ready or connected?"}
    Radio -- "Yes" --> Check
    Check -- "No" --> Stop["Check the MPC Bluetooth settings<br/>and audio support"]
    Check -- "Yes" --> Known
    Known{"Already paired?"}
    Known -- "Yes" --> Select["Select the MPC as audio output<br/>on the source device"]
    Known -- "No" --> Pair["Turn on PAIR MODE<br/>while ready"]
    Pair --> Match["Select the MPC by its Bluetooth name<br/>and complete pairing on the source"]
    Match --> Close["Turn off PAIR MODE<br/>after connecting"]
    Close --> Select
    Select --> Play["Start playback on the source<br/>and check the input meters"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Pair,Play hero;
```

<a id="02-bt-states"></a>
## Read the Bluetooth indicator

The indicator is a summary, not a sequence of required steps. `Ready` and `BLUETOOTH OFF` both use the unlit indicator. If the display reports `NO BLUETOOTH ON THIS MPC` or `BT AUDIO UNAVAILABLE`, check Bluetooth availability and audio support on the MPC.

A connection alone does not mean audio is arriving. Start playback and check the stereo meters. Track title, artist, phone volume and response to `PREV TRACK`, `PLAY / PAUSE` and `NEXT TRACK` depend on the source device and app.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Read the Bluetooth indicator
    accDescr: The indicator shows the highest priority active state. Read the status text for details.
    Listen{"Plugin listening?"} -- "No" --> Idle["0: Off or idle<br/>Read the status text"]
    Listen -- "Yes" --> Audio{"Streaming?"}
    Audio -- "Yes" --> Stream["3: Streaming"]
    Audio -- "No" --> Device{"Connected?"}
    Device -- "Yes" --> Conn["2: Connected"]
    Device -- "No" --> Pair{"Pairing active?"}
    Pair -- "Yes" --> Visible["1: Pairing"]
    Pair -- "No" --> Idle

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Stream hero;
```

<a id="03-capture-audio"></a>
## Record and monitor on SPEAKER

With `REC BUFFER` on, incoming audio fills a rolling buffer in RAM. **Capacity is 4 minutes on 32-bit ARM or 10 minutes on 64-bit ARM**, with a 2-minute fallback if the initial allocation fails. Read the actual capacity next to the elapsed time. Once full, new frames replace the oldest ones.

- `REC` means history is advancing. `PAUSED` means recording is enabled but has no incoming signal to store. Long silences can be skipped.
- Turn `REC BUFFER` off to hold the current history. `PURGE` clears it, but leaves the grabbed sample and exported files alone. Saving a project does not save the rolling buffer.
- `BT MONITOR` controls the live feed. `ALWAYS` keeps it audible while playing chops. `DUCK` suppresses it on sampler hits and can request a pause on the source. `MUTE` silences monitoring without switching off recording. A local audition or practice loop takes priority over live monitoring.

The plugin applies phone volume, `BASS`, `MID`, `TREBLE` and `MASTER` after recording. To capture quietly without asking the phone to pause, use `MUTE`.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Record and monitor on SPEAKER
    accDescr: The rolling buffer receives decoded audio before live monitoring, speaker EQ and master gain.
    Source["Bluetooth source"] --> Decode["SBC decoding and loss concealment"]
    Decode --> In["Rate conversion and jitter buffer"]
    In --> Gate{"REC BUFFER on<br/>and signal present?"}
    Gate -- "Yes" --> Ring["Rolling RAM buffer<br/>4 or 10 minutes, 2 if RAM is tight"]
    Gate -- "No" --> Hold["Keep history without adding frames"]
    Ring --> Read["CAPTURE, PRACTICE<br/>or EXPORT with FULL"]
    Ring -. "PURGE" .-> Clear["Clear history"]
    In --> Monitor["Live monitor path<br/>Practice pitch and focus, speaker EQ"]
    Monitor --> Gain["Phone volume and BT MONITOR<br/>ALWAYS / DUCK / MUTE"]
    Gain --> Output["Output mix and MASTER"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Ring,Output hero;
```

<a id="04-sample-handling"></a>
## Select on CAPTURE and shape on SAMPLE

### CAPTURE: find a phrase

1. Choose `FULL` for all available history, `1M` for up to a minute or `15S` for up to 15 seconds. Use the arrows to pan a zoomed view. Move `TAPE POS` to the start of a phrase. At the live edge, the window ends at the newest audio.
2. Choose `GRAB BARS` (1, 2, 4, 8 or 16). `AUTO` estimates the tempo, `PROJ` follows the project tempo and `MAN` uses your BPM setting. Repeated taps on `TAP TEMPO` set a manual tempo. A grab cannot exceed the available history or 32 seconds, even at 16 bars.
3. Check the highlighted region with `LOOP AUDITION`. Pick the [slice layout](#06-chop-slice) and tap `GRAB`. This stops local auditions, requests a pause on the source, replaces the sample and resets slice edits. `FULL` and `1M` allow a downbeat adjustment; `15S` limits alignment to a nearby beat. Check the result by ear, especially on music with a weak pulse.

`LIVE` returns to the newest history, ends `LOOP AUDITION` and requests playback on the source. **FLIP can replace your grab:** with enough recorded material it searches for a different energetic passage and grabs it. With little history it rotates the pad mapping instead.

### SAMPLE: shape the whole grab

Tap `PLAY SAMPLE` to loop the whole sample and `STOP SAMPLE` to stop. Use `PAD LEVEL` for the audition and pads. Each of the three rows has its own power switch so you can compare settings:

- **Tone:** `PITCH`, `FINE`, `STEM FOCUS` and `STEM AMT`. The focus selector on **EXPORT** shares this setting.
- **FX:** `CUTOFF`, `RESO`, `DRIVE` and `LO-FI`.
- **Envelope:** `ATTACK`, `DECAY`, `SUSTAIN` and `RELEASE` shape playback. They are not printed into exported WAVs.

These settings are separate from the pitch and focus controls on **PRACTICE**.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Select on CAPTURE and shape on SAMPLE
    accDescr: CAPTURE copies a section of history. SAMPLE controls the whole grab and has three row switches.
    subgraph Capture["CAPTURE"]
        View["Zoom FULL / 1M / 15S<br/>and set TAPE POS"]
        View --> Size["GRAB BARS: 1 / 2 / 4 / 8 / 16<br/>BPM MODE: AUTO / PROJ / MAN"]
        Size --> Hear["Check the window with LOOP AUDITION"]
        Hear -. "Adjust" .-> View
        Hear --> Grab["GRAB: copy up to 32 seconds<br/>and build slices"]
    end
    subgraph Sample["SAMPLE"]
        Play["PLAY SAMPLE: loop the whole grab"]
        Play --> Tone["Tone: PITCH, FINE,<br/>STEM FOCUS and STEM AMT"]
        Tone --> Fx["FX: CUTOFF, RESO,<br/>DRIVE and LO-FI"]
        Fx --> Env["Envelope: ATTACK, DECAY,<br/>SUSTAIN and RELEASE"]
    end
    Grab --> Play
    Env --> Next["Edit chops on SLICE<br/>or save on EXPORT"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Grab,Play hero;
```

<a id="05-practice-studio"></a>
## Rehearse and print on PRACTICE

Use the rolling buffer directly. You do not have to grab or slice anything first.

1. Zoom with `FULL`, `1M` or `15S`. Drag the loop edges to resize the selection or the center grip to move it. Use `-1 BAR` and `+1 BAR` to shift it by a bar. `PLAY / PAUSE` toggles the loop and `RESTART` returns to its start. Starting the loop requests a pause on the source.
2. Set `SPEED` from 50% to 130% for **loop playback**. The header shows the playback BPM and the length in bars of four beats, or in beats for an incomplete bar. Slowing the loop changes the BPM, not the beat count. `PITCH` (±12 semitones), `FINE TUNE` (±50 cents), `STEM FOCUS` and `FOCUS AMT` also affect live Bluetooth monitoring. The live stream keeps its original speed. [Stem Focus](architecture.md#09-stem-focus) emphasizes or reduces parts of a mix; it does not extract clean individual tracks.
3. Tap `SET BOOKMARK`, then a slot from A to D to store or replace a region. With the switch off, tap a saved slot to recall it. During loop playback the jump waits for a loop boundary. Bookmarks point into temporary history. Export any section you want to keep before the buffer wraps, you clear it or you close the project.
4. Set `PAD MODE` to `Chops` to play sampled slices, `Drums` for the built-in drum sounds or `Remote` to control the loop. With Chromatic C1 mapping, Remote pads A01 to A04 control playback, restart and bar shifts; A05 to A08 recall bookmarks and A09 to A16 select focus modes. Switch back to `Chops` for normal sample playback.

**Hands-free control:** if the MPC routes MIDI controller messages to the instrument, CC 64 toggles the loop. A second press within 400 ms requests a restart. CC 80 to 83 recall bookmarks A to D, CC 85 and 86 change speed by five percentage points, and CC 87 cycles the Practice focus mode.

**To print a backing track:** set `TO:` and `DIR:` on **EXPORT**, then tap `EXPORT LOOP` on **PRACTICE**. It takes up to the first 90 seconds of the selected source region and renders Practice focus, speed, pitch and fine tuning into one WAV. Slowing the loop can make the file longer than 90 seconds. The WAV excludes your pad performance, speaker EQ and **SAMPLE** processing. Check the status message for the save result.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Rehearse and print on PRACTICE
    accDescr: Live monitoring and loop playback use separate timing. Only EXPORT LOOP prints the practice settings.
    Source["Live Bluetooth"] --> Live["Monitor at source speed<br/>with Practice pitch and focus"]
    Source -- "REC BUFFER" --> History["Rolling RAM buffer"]
    History --> Range["Set loop edges or move the region<br/>FULL / 1M / 15S"]
    Marks["Bookmarks A to D"] -. "Recall" .-> Range
    Range -. "SET BOOKMARK" .-> Marks
    Range --> Settings["SPEED 50 to 130%<br/>PITCH, FINE TUNE and STEM FOCUS"]
    Settings --> Hear["PLAY / PAUSE or RESTART<br/>Listen to the loop"]
    Pads["PAD MODE<br/>Chops / Remote / Drums"] -. "Play along or control" .-> Hear
    Settings --> Print["EXPORT LOOP<br/>Up to 90 seconds of source"]
    Print --> Wav["One processed WAV<br/>No pad performance"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Hear,Print hero;
```

<a id="06-chop-slice"></a>
## Choose a slice mode and edit chops

Choose `SLICE MODE` and `SLICES` on **CAPTURE** before detailed editing. **Changing the mode or count resets per-slice edits.** Changing `AUTO SENSE` resets edits only in `AUTO` mode.

- `GRID` divides the grab rhythmically and adjusts internal cuts toward nearby attacks and zero crossings. Try four bars and 16 slices for roughly one beat per pad.
- `AUTO` looks for attacks across frequency bands. Raise `AUTO SENSE` for quieter attacks. The slicer can divide long gaps when it finds too few hits.
- `KEYS` uses grid cuts. Select a slice on **SLICE** and tap `PLAY SLICE` to make it the note source. Play it chromatically around MIDI note 60.

For sequential pads in `GRID` or `AUTO`, select **Pad Bank A** on the MPC and set **Practice > Pad Mode** to **Chops**. With the [Chromatic C1 note map](../README.md#set-up-the-pads), A01 sends MIDI note 36. The map repeats after the slice count, up to 64 slices across A01 to D16. The bank buttons on **Export** choose where to save slices, not which bank you're playing.

On **SLICE**, select a chop with `SLICE` or a mapped pad. Use `VIEW` to switch between `ALL` and `ZOOM`. Adjust `START` and `END` with the controls or markers, then check the neighboring chops because boundaries can be shared. `PITCH`, `LEVEL`, `REVERSE` and `LOOP` apply to the selected slice. `GRID SHIFT` moves the layout; `PLAY MODE` (`CHOKE`, `POLY`, `GATE`) is shared across sampler voices. `NORMALIZE` adjusts the **whole sample** toward a peak of -0.5 dBFS, not just the selected slice.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Choose a slice mode and edit chops
    accDescr: CAPTURE sets the slice layout. SLICE edits the current chop and controls sampler playback.
    Count["CAPTURE: choose 8 / 16 / 32 / 64 slices"] --> Mode{"SLICE MODE"}
    Mode -- "GRID" --> Grid["Rhythmic divisions<br/>with onset and zero-crossing adjustment"]
    Mode -- "AUTO" --> Auto["Detect attacks<br/>using AUTO SENSE"]
    Mode -- "KEYS" --> Keys["Grid divisions<br/>Play one slice chromatically"]
    Grid --> Select
    Auto --> Select
    Keys --> Select
    Select["SLICE: select a chop<br/>VIEW: ALL or ZOOM"] --> Trim["Edit START and END"]
    Trim --> Sound["Set PITCH, LEVEL,<br/>REVERSE and LOOP"]
    Sound --> Test["PLAY SLICE and check the pads"]
    Test -. "Adjust" .-> Trim
    Test --> Save["EXPORT: GRAB or PAD"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Test hero;
```

<a id="07-export"></a>
## Choose what EXPORT writes

### Pick the source and file type

- **`SOURCE: FULL`** saves all available rolling history in chronological order as one WAV. It ignores `TARGET`, `PAD AUDIO`, the zoom window and both sets of processing controls. Switch `REC BUFFER` off first if you want history to stay fixed during the write.
- **`SOURCE: GRAB`** uses the current sample and its slice map. **`SOURCE: PAD`** uses the slice selected by `SLICE`. With either source, `TARGET: WAV` writes audio files only. `NEW KIT` and `ADD KIT` write an MPC Drum Program (`.xpm`) and its associated audio.
- **`PAD AUDIO: FULL GRAB`** keeps the whole sample in one WAV, even for `PAD`. A program uses start and end markers to play just the assigned region. **`TRIMMED`** writes each selected region separately with short edge fades. For a single isolated hit choose `PAD` + `TRIMMED` + `WAV`.

### Know what gets printed

For `GRAB` and `PAD`, the audio includes enabled **SAMPLE** focus and FX. A kit combines whole-sample tuning with slice pitch in the `.xpm`, alongside slice level, reverse, loop, bounds and the `PAD CHOKE` assignment. A WAV-only export renders whole-sample pitch and fine tuning, but does not bake in slice pitch, level, reverse or loop. Neither route records the playback envelope, output mix or **PRACTICE** settings. For a processed practice WAV use [EXPORT LOOP](#05-practice-studio).

### Assign pads and save

1. For a kit, choose `TARGET PAD` with the control or 4×4 map in bank A, B, C or D. `GRAB` fills consecutive pads from that position through D16 at most; choose A01 to fit all 64. `PAD` assigns one slot. Set `PAD CHOKE` to `MUTE GRP` or `POLY`.
2. `TARGET: NEW KIT` creates a new program. `ADD KIT` updates the active BlueTape kit, not an arbitrary MPC track. It can replace occupied slots. With no active kit, it starts one. Keep the kit and its WAVs together. If the saved program or drive no longer matches, check the destination or start a new kit.
3. Choose `TO:` and `DIR:`. `External` tries a writable external drive first, then internal storage. `Internal` goes straight to internal storage. The plugin's `Exports` folder is the last fallback. `BT Exports` means `BT Sampler Exports`; the other directory choices are `Samples`, `Drum Kits` and `Drive Root`. For a new kit or a set of trimmed slices, `FOLDER` selects `KIT DIR` or `FLAT`.
4. Check `DRIVE:` and tap `EXPORT TO MPC` to write. The **receipt appears after a successful save**. Read the actual location, then tap `OK` to dismiss it. Load the `.xpm` or WAV from the MPC browser.

The separate `NEW KIT` **button** clears the active kit selection and returns the target to A01 without deleting files. `UNDO PAD` restores a previous kit assignment and can rewrite the active `.xpm`. It does not remove exported WAVs.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Choose what EXPORT writes
    accDescr: FULL saves history directly. GRAB and PAD use the sample bank and can produce WAV files or a drum program.
    Dest["Set TO and DIR<br/>Check the drive preview"] --> Source{"SOURCE"}
    Source -- "FULL" --> Buffer["Entire available buffer<br/>One WAV, no sample processing"]
    Source -- "GRAB" --> All["Current grab and slice map"]
    Source -- "PAD" --> One["Select one SLICE"]
    All --> Audio
    One --> Audio
    Audio["PAD AUDIO: FULL GRAB for the whole sample<br/>or TRIMMED for slice audio"] --> Target{"TARGET"}
    Target -- "WAV" --> Files["WAV files only"]
    Target -- "NEW KIT" --> New["Start a new program"]
    Target -- "ADD KIT" --> Add["Use the active kit<br/>or start one if empty"]
    New --> Map
    Add --> Map
    Map["Choose TARGET PAD and PAD CHOKE<br/>Program plus WAV files"] --> Save
    Files --> Save
    Buffer --> Save["Tap EXPORT TO MPC"]
    Save -- "Success" --> Receipt["Read the saved location<br/>Tap OK to dismiss"]

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class Save,Receipt hero;
```

<a id="08-tab-navigation"></a>
## Six tabs in screen order

Screen-mode Q-Links follow the six tabs in this order, with banks arranged `RowTopDown`. The lines show screen order, not a required path. For instance, you can go straight from **SPEAKER** to **PRACTICE**. `LOOP AUDITION`, `PLAY SAMPLE` and the practice loop take turns: starting one replaces the other local playback mode.

```mermaid
%%{init: {"theme":"base","themeVariables":{"background":"transparent","primaryColor":"#2b2416","primaryBorderColor":"#c9a24b","primaryTextColor":"#f3e9d2","lineColor":"#c9a24b","edgeLabelBackground":"#2b2416","clusterBkg":"#241d12","clusterBorder":"#c9a24b","noteBkgColor":"#241d12","noteTextColor":"#f3e9d2","textColor":"#f3e9d2","fontFamily":"Arial, sans-serif","fontSize":"15px"},"htmlLabels":false,"flowchart":{"wrappingWidth":310,"nodeSpacing":28,"rankSpacing":32,"padding":12},"themeCSS":".edgeLabel rect {opacity: 1 !important;}"}}%%
flowchart TD
    accTitle: BlueTape 3.4.0: Six tabs in screen order
    accDescr: Tab order is independent of workflow. PRACTICE can use the rolling buffer without a grab.
    T1["1 · SPEAKER<br/>Connect, monitor and record"]
    T2["2 · CAPTURE<br/>Find a phrase and choose a slice layout"]
    T3["3 · SAMPLE<br/>Audition and shape the whole grab"]
    T4["4 · SLICE<br/>Adjust individual chops"]
    T5["5 · EXPORT<br/>Save a kit, pad, grab or buffer"]
    T6["6 · PRACTICE<br/>Loop, rehearse and print a WAV"]
    T1 --- T2 --- T3 --- T4 --- T5 --- T6

    classDef hero fill:#3a2f1b,stroke:#c9a24b,color:#f5e9c8,stroke-width:2px;
    class T3,T6 hero;
```
