# Compatibility and testing

BlueTape adds Bluetooth audio reception to compatible standalone MPCs on MPC OS 3.10.1 or newer. It needs access to the adapter and the firmware's Bluetooth media services. Bluetooth MIDI alone doesn't tell you whether those services are available.

Reports from both older 32-bit and newer 64-bit devices are welcome. The Akai Force and desktop DAWs are not release targets.

## MPC Live III

On December 22, 2026, we installed BlueTape 3.4.0 on the internal NVMe drive of an [MPC Live III (Gen2) running MPC OS 3.11.0.12](../tested.json). All 235 files read back from the drive matched the installer byte for byte.

The [cassette tile](img/browser.png), BlueTape headers and Practice dividers all displayed correctly. The [six-page tour](features.md) shows the same session, from the stereo meters moving during Bluetooth playback to an eight-bar loop set to 69% speed. We checked the New Kit settings on Export without writing a kit.

SHA-256 of the installer used for this hardware check, before the pad instructions were added: `19f211de02b2b30c32859dd8f0aca64caf177fef3e46141edcb6fa7af2cb5353`

## Troubleshooting

- **Missing from the browser:** Check both Enhancements switches and the folder path. `VST2 Plugins/Vellum - VST - BT Sampler/plugin.json` must exist without an extra wrapper folder. Try an SD card or USB drive if the current drive cannot run plugins. Save and restart.
- **No Bluetooth:** Check the MPC's Bluetooth settings and use one instance of BlueTape. If the receiver is off, switch Bluetooth on in Speaker. If the adapter or audio profile is unavailable, pairing cannot proceed. Record the exact status for a device report.
- **Phone connected, no recording:** Choose the MPC as the phone's media output, play audio and watch the input meters. Check **Rec Buffer**. **Mute** affects monitoring only. Phone transport and track information vary by player.
- **Q-Links show another page:** In Screen mode, select the top row and touch the first knob without turning it. In tab order it should read **Master**, **Tape Pos**, **Sample Pitch**, **Slice Start**, **Export Mode**, **Speed**. Slice Start on Sample and Speed on Export match the old five-page layout. Save your work and compare against a new instance in an empty project, without a saved template. Report the model, OS, tab and overlay labels for both. Do not reset unrelated Q-Link assignments.
- **Pads show C01 to C16:** Press **Pad Bank A** on the MPC. BlueTape receives notes from the MPC and can't switch the hardware bank.
- **Pads trigger the wrong slices:** [Check the note map](../README.md#set-up-the-pads) and set **Practice > Pad Mode** to **Chops**. For separate chops, use **Grid** or **Auto** on Capture. **Keys** plays one slice at different pitches. Changing Slice Mode resets slice edits.
- **Missing export:** Read the drive and path on the completion card. Check internal storage if external storage was not writable, then the plugin's `Exports` folder. Check free space. Keep the XPM with its samples.
- **Dropouts:** Try a new project with one instance, Sample and Practice Stem Focus set to Full, speed 100% and tuning at zero. Compare this with the settings that produced the problem.

## Hardware checklist

Use the exact zip under review. Save work first. Use a copy of a project and audio you own. Record plugin version, OS version from About, device model, download checksum, install medium and test date.

1. Install from the manual zip and restart. Check the browser tile, all six tabs, text at arm's length, Q-Link rows, touch targets and transport indicators. Check the Screen mode labels above in both directions. In a scratch project with playback stopped, turn Sample Pitch slightly and verify it changes the on-screen pitch, not the Slice Start marker. Restore the value afterward.
2. Note the starting Bluetooth settings. With the adapter off, loading a project should not switch it on. Enable it deliberately. Pair a phone, exit pairing, then reconnect the known phone. Check an already paired Bluetooth MIDI controller throughout.
3. Stream for at least five minutes. Check the meters, recording duration, pause, reconnect and monitor mute. Listen for glitches. Watch CPU with Practice slowdown and Stem Focus on and off.
4. Capture a known phrase in Auto and Manual. Check Live and a previous region, Loop Audition, Grab, Sample row bypass, slice tuning, held notes and a bank change. With a fresh 16-slice Grid grab and Chromatic C1, check that A01, A02 and A16 select slices 1, 2 and 16. Check the loop boundaries by ear.
5. Save a copy. Reload it. Check the grab, chosen preset and edits. No pairing, transport, export, stale confirmation or destructive action should start from a saved button.
6. With no removable media, check an External export falls back visibly. Repeat on a writable card or USB drive with a different name. Test New Kit, Add Kit, Pad, Full and WAV. Open the XPM and play the saved pads. Check the receipt against the browser.
7. In Practice, drag the loop to 30 beats and then 32. Check that **30 BEATS** changes to **8 BARS** and stays visible. Change the speed and verify only the BPM changes. Save and recall A to D. Tap both arrows on Pad Mode, Stem Focus and Export's DIR. Compare Full, No Vocals and Drums on a mix with clear vocals and snare hits. Play the exported loop and check its first and last beats. Confirm the sample kit has not inherited Practice processing.
8. Disconnect the phone, remove the track and compare Bluetooth settings with the starting state. Active connections take priority over powering down the adapter. Check for hangs when reopening the project.

Please use the [device report template](../.github/ISSUE_TEMPLATE/device-report.md). Mark skipped steps explicitly. Crop screenshots to the plugin panel and remove personal device, project and track names.

## What the automated tests cover

`python3 scripts/build.py` runs the DSP, protocol, storage, state and integration tests, then tests the native plugin using the SDK host. A synthetic stream starts **after** Bluetooth decoding. It exercises the production recording, grab, audition, kit, practice loop, full WAV and project code in a temporary directory. Mock mount tables and BlueZ messages cover alternative drives and adapter states.

Synthetic DSP fixtures check syncopated grooves against double-tempo errors, fast beats against accidental halving, and loop snapping near the live edge. Stem tests measure sustained centered hiss and short impacts separately. Impulses at the start, middle and last frame check offline alignment at 44.1 and 48 kHz. These tests cannot predict how much vocal bleed a particular mix will have.

`python3 scripts/test_arm.py --stress` runs the actual two ARM libraries with the SDK host in network-isolated Linux containers. This checks ABI compatibility, rendering, varying block sizes, presets, randomized parameters, saved state and clean unload. Emulation cannot measure real MPC CPU headroom, touch behavior, wireless reliability or firmware permissions. Those require the hardware checklist.
