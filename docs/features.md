# A tour of Vellum BlueTape

These screenshots show BlueTape 3.4.0 running on an [MPC Live III with MPC OS 3.11.0.12](testing.md#mpc-live-iii). The MPC lists the instrument as **BT Sampler**. Look for the [BlueTape cassette in the instrument browser](img/browser.png).

[Speaker](#speaker) · [Capture](#capture) · [Sample](#sample) · [Slice](#slice) · [Export](#export) · [Practice](#practice)

Tap the left or right arrow on **Stem Focus**, **Pad Mode** or **DIR** to move one choice at a time.

## Speaker

![Speaker showing the song and artist, stereo Bluetooth levels and the rolling buffer recording](img/speaker.png)

Pair a phone, then turn **Pair Mode** off. Previously paired devices can reconnect without opening pairing again. Track names, volume feedback and transport controls depend on the phone and player.

**Rec Buffer** keeps a rolling stereo recording in memory. Turning it off pauses recording. **Mute** silences the monitor without stopping the recording. Speaker EQ changes what you hear, not what you capture.

History holds up to 4 minutes on 32-bit builds or 10 minutes on 64-bit builds, with a shorter fallback when memory is tight. Old audio rolls out. Save what you need before leaving the project. A project can keep a grab and its edits, not the entire recording.

## Capture

![Capture with eight bars highlighted at 115.1 BPM and Grid set to 16 slices](img/capture.png)

Use **Live** for the most recent bars or move **Tape Pos** back to a phrase. Zoom to a minute or 15 seconds for finer placement. **Loop Audition** previews the highlighted region. Choose 1, 2, 4, 8 or 16 bars, up to 32 seconds per grab. Use the project tempo or tap a tempo if Auto misses the beat.

Choose Grid for even chops, Auto for transients or Keys for pitched playing. Pick 8, 16, 32 or 64 slices and tap **Grab**. This replaces the current grab and requests a pause on the phone. **Flip** looks for a new section or shifts the starting slice if there is too little history.

## Sample

![Sample showing a 16-second grab above the tuning, Stem Focus, filter and envelope controls](img/sample.png)

Play the whole grab. Tune it, bring a part of the mix forward with **Stem Focus**, add filter, drive or lo-fi color, then shape the envelope. The power switch at the right of each row lets you compare that row with bypass. Stem Focus estimates parts from a stereo mix. Expect some bleed.

## Slice

![Slice 11 on pad A11 with start and end markers around a 1.03-second chop](img/slice.png)

Select a slice and use **Play Slice** to hear your edits. Adjust its start, end, level, pitch, reverse or loop. Choose Choke to cut off the previous voice, Poly to overlap voices, or Gate for held notes. Choose your slice mode, count and Auto sensitivity before fine edits: slicing again resets them. Sensitivity has no effect in Grid or Keys.

If the MPC opens on **Bank C**, press **Pad Bank A** to start on the first chop. Set **Practice > Pad Mode** to **Chops**. With the [Chromatic C1 setup](../README.md#set-up-the-pads), banks A through D send MIDI notes 36 to 99.

<details>
<summary>Check the Bank A layout on the Live III</summary>

The small label **A01** is the pad. **C1** is the note it sends. If the layout matches, leave **Edit Note Map** alone.

![Pad Perform with Custom selected. Bank A starts at C1 on the bottom left and ends at D♯2 on the top right.](img/pad-perform.png)

</details>

## Export

![New Kit selected, ready to export 16 slices to pads A01 through A16](img/export.png)

**Grab** exports the chops. **Pad** exports one selected slice. **Full** saves the entire available recording as one unprocessed WAV, regardless of the kit controls.

- **New Kit** writes a drum program and its audio. Start at A01. **Add Kit** adds to the active exported kit, not an arbitrary program from the browser. Select a destination pad on the map. Keep all referenced WAVs with the `.xpm`.
- **Full Grab** keeps the backing audio and slice boundaries. **Trimmed** cuts out individual audio regions. Choose **WAV** for audio without a program.
- Sample filter, drive, lo-fi and stem settings can affect exported audio. Global sample tuning is stored in kits or rendered for WAV export. Practice processing is separate.
- **TO** chooses External or Internal. External tries writable mounted media first, then internal storage. Check **Drive** for the volume BlueTape found. The screenshot shows a SATA drive, but you don't need one. **DIR** selects BT Exports, Samples, Drum Kits or the drive root. **Kit Dir** groups a kit's files in their own folder.

Tap **Export to MPC** once. The card reports a completed save, not a request for permission. Read the destination before dismissing it. Long paths scroll. If normal storage is unavailable, the last resort is `Exports` inside the plugin folder. Back it up before replacing or removing the plugin.

## Practice

![Practice with an eight-bar loop at 69% speed, showing 82.7 BPM alongside the original 119.8 BPM](img/practice.png)

Loop part of the rolling recording. Drag the ends to resize the loop, move the middle to reposition it or step by a bar. The header keeps the loop length beside the BPM: 30 beats reads **30 BEATS**, while 32 reads **8 BARS**. Slow down to 50% or speed up to 130% and adjust pitch independently. The beat count stays the same.

Tap **Set Bookmark**, then A, B, C or D to store a spot. Tap a saved slot to return while the audio is still in memory. Pad Mode switches between Chops, Remote controls and a synthesized drum kit.

**Export Loop** writes a separate WAV using the Practice speed, tuning and focus settings. The source selection is capped at 90 seconds. This does not replace the grab.

[Installation](../README.md) · [Testing and troubleshooting](testing.md)
