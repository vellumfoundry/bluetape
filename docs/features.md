# A tour of Vellum BlueTape

These previews use the 3.4.0 skin with simulated audio and display values. The MPC lists the instrument as **BT Sampler**. For hardware results, see [compatibility and testing](testing.md).

[Speaker](#speaker) · [Capture](#capture) · [Sample](#sample) · [Slice](#slice) · [Export](#export) · [Practice](#practice)

Tap the left or right arrow on **Stem Focus**, **Pad Mode** or **DIR** to move one choice at a time.

## Speaker

![Speaker controls and rolling recording meter](img/speaker.png)

Pair a phone, then turn **Pair Mode** off. Previously paired devices can reconnect without opening pairing again. Track names, volume feedback and transport controls depend on the phone and player.

**Rec Buffer** keeps a rolling stereo recording in memory. Turning it off pauses recording. **Mute** silences the monitor without stopping the recording. Speaker EQ changes what you hear, not what you capture.

History holds up to 4 minutes on 32-bit builds or 10 minutes on 64-bit builds, with a shorter fallback when memory is tight. Old audio rolls out. Save what you need before leaving the project. A project can keep a grab and its edits, not the entire recording.

## Capture

![Capture tape position and highlighted grab window](img/capture.png)

Use **Live** for the most recent bars or move **Tape Pos** back to a phrase. Zoom to a minute or 15 seconds for finer placement. **Loop Audition** previews the highlighted region. Choose 1, 2, 4, 8 or 16 bars, up to 32 seconds per grab. Use the project tempo or tap a tempo if Auto misses the beat.

Choose Grid for even chops, Auto for transients or Keys for pitched playing. Pick 8, 16, 32 or 64 slices and tap **Grab**. This replaces the current grab and requests a pause on the phone. **Flip** looks for a new section or shifts the starting slice if there is too little history.

## Sample

![Sample audition, pitch, stem focus, filter and envelope](img/sample.png)

Play the whole grab. Tune it, bring a part of the mix forward with **Stem Focus**, add filter, drive or lo-fi color, then shape the envelope. The power switch at the right of each row lets you compare that row with bypass. Stem Focus estimates parts from a stereo mix. Expect some bleed.

## Slice

![Slice editor with start and end markers](img/slice.png)

Select a slice and use **Play Slice** to hear your edits. Adjust its start, end, level, pitch, reverse or loop. Choose Choke to cut off the previous voice, Poly to overlap voices, or Gate for held notes. Choose your slice mode, count and Auto sensitivity before fine edits: slicing again resets them. Sensitivity has no effect in Grid or Keys.

For the hardware pads use **Pad Perform > Custom > Edit Note Map > Chromatic C1**. Banks A through D send MIDI notes 36 to 99. Set Practice's **Pad Mode** to Chops for normal sampling.

## Export

![Export pad map, destination and program choices](img/export.png)

**Grab** exports the chops. **Pad** exports one selected slice. **Full** saves the entire available recording as one unprocessed WAV, regardless of the kit controls.

- **New Kit** writes a drum program and its audio. Start at A01. **Add Kit** adds to the active exported kit, not an arbitrary program from the browser. Select a destination pad on the map. Keep all referenced WAVs with the `.xpm`.
- **Full Grab** keeps the backing audio and slice boundaries. **Trimmed** cuts out individual audio regions. Choose **WAV** for audio without a program.
- Sample filter, drive, lo-fi and stem settings can affect exported audio. Global sample tuning is stored in kits or rendered for WAV export. Practice processing is separate.
- **TO** chooses External or Internal. External tries writable mounted media first, then internal storage. The display shows the selected volume. **DIR** selects BT Exports, Samples, Drum Kits or the drive root. **Kit Dir** groups a kit's files in their own folder.

Tap **Export to MPC** once. The card reports a completed save, not a request for permission. Read the destination before dismissing it. Long paths scroll. If normal storage is unavailable, the last resort is `Exports` inside the plugin folder. Back it up before replacing or removing the plugin.

## Practice

![Practice loop handles, transport and four bookmarks](img/practice.png)

Loop part of the rolling recording. Drag the ends to resize the loop, move the middle to reposition it or step by a bar. The header keeps the loop length beside the BPM: 30 beats reads **30 BEATS**, while 32 reads **8 BARS**. Slow down to 50% or speed up to 130% and adjust pitch independently. The beat count stays the same.

Tap **Set Bookmark**, then A, B, C or D to store a spot. Tap a saved slot to return while the audio is still in memory. Pad Mode switches between Chops, Remote controls and a synthesized drum kit.

**Export Loop** writes a separate WAV using the Practice speed, tuning and focus settings. The source selection is capped at 90 seconds. This does not replace the grab.

[Installation](../README.md) · [Testing and troubleshooting](testing.md)
