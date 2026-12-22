![Vellum BlueTape, Bluetooth streaming and sampling](docs/img/bluetape.png)

**BlueTape lets you play music from your phone through your MPC over Bluetooth.** Leave the charger plugged in.

With **Rec Buffer** on, you can grab the last four bars and play them on the pads. Or loop a guitar part and slow it down without changing the pitch.

[Install](#install) · [Set up the pads](#set-up-the-pads) · [See all six pages](docs/features.md) · [Compatibility](docs/testing.md)

## Install

You need a compatible Bluetooth-equipped standalone MPC running **MPC OS 3.10.1 or later**. BlueTape adds the audio receiver. Support depends on the model and firmware. The same download covers 32-bit and 64-bit MPCs.

BlueTape keeps the name **BT Sampler** on the MPC so existing projects can find it. If you already have BT Sampler, [back up your exports before updating](#before-you-update).

1. In **Releases**, download `bluetape-3.4.0-mpc-sdk.zip`, not the source code or a single-CPU archive.
2. Unzip it. Copy the whole `Vellum - VST - BT Sampler` folder into `VST2 Plugins` at the top of an SD card, USB drive or internal drive. Create `VST2 Plugins` if needed.
3. In **Preferences > Enhancements (Beta)**, turn on **Enable Enhancements** and **External Plugin Support**. Save your work and restart.
4. Add a plugin instrument track and choose **External Plugins > BT Sampler**. Look for the BlueTape cassette.

![BlueTape cassette tile](skins/browser_images/soundsmode.png)

<details>
<summary>Show BlueTape in the MPC Live III instrument browser</summary>

![BlueTape selected in the first column of the third row on the Instruments screen](docs/img/browser.png)

</details>

## Set up the pads

If BlueTape opens on **C01 to C16**, press **Pad Bank A** on the MPC. The MPC chooses the bank. If the pads now play the chops in order, you're done. You can skip pad setup for Bluetooth playback.

If the pads skip slices or start on the wrong one, check the **BT Sampler** track's note map:

1. Press **Notes** on the Live III or tap **Pad Perform** in the Track section of **Main**.
2. Tap **Custom**. Look at the bottom row of Bank A. If it reads **C1, C♯1, D1, D♯1** and matches [this layout](docs/img/pad-perform.png), no edits are needed.
3. If the layout differs, tap **Edit Note Map**. Press the bottom-left pad (**A01**) or select it in the **Pad** field. Choose **Chromatic C1** under **Presets**. This sets the whole map, not just A01.
4. Verify **A01 = C1 (MIDI note 36)** and **A02 = C♯1**, then close Pad Perform.

To check the result, set **Practice > Pad Mode** to **Chops**. With a fresh **Grid** or **Auto** grab, open **Slice** and press **A01**, then **A02**. You should see slices **1**, then **2**.

## Your first kit

![Speaker on the MPC Live III with both Bluetooth level meters active and nine seconds recorded](docs/img/speaker.png)

- **Speaker:** Start with the volume low. Turn Bluetooth on if needed. Tap **Pair Mode**, select the MPC on your phone, then turn Pair Mode off. Leave **Rec Buffer** on and play some music.
- **Capture:** Let a few bars go by. Tap **Grab**. Try the [pads](#set-up-the-pads) or tap **Play Slice** on Slice.
- **Export:** Choose **Grab** and **New Kit**. Check the drive, tap **Export to MPC**, then open the saved `.xpm` in the MPC browser. Keep the WAV files with it.

## Playing along

Open **Practice** and drag the loop handles around the part you're learning. **Speed** slows it down. If the guitars are tuned to E♭ and yours is in standard tuning, set **Pitch** to **+1 st**. Use **Fine Tune** if the recording is a little off A440.

![Practice on the MPC Live III with an eight-bar loop selected and speed set to 69%](docs/img/practice.png)

Here the loop slows from 119.8 to 82.7 BPM without changing pitch. [More ways to use BlueTape](docs/user-workflows.md).

## Before you update

Back up projects and any files in the plugin's `Exports` folder. Replace the whole plugin folder and restart. To uninstall, remove that folder after backing it up.

Bluetooth audio depends on the model and firmware, not just Bluetooth MIDI. Both CPU builds are simulator-tested. See [hardware reports and troubleshooting](docs/testing.md) before relying on a specific device. Use only audio you have permission to sample.

## Open source

Build and test with `python3 scripts/build.py`. [Contributing](CONTRIBUTING.md) · [How it works](docs/architecture.md) · [Changes](CHANGELOG.md)

Thanks to inMusic for the MPC Plugin SDK, Antoine Soulier and Google's libsbc contributors, Geraint Luff and Signalsmith Audio for time stretching, and the [Open MPC](https://open-mpc.github.io/) community for its tools and documentation. The skin uses backplates made with Google's Nano Banana. AI coding assistants helped develop the plugin.

[MIT license](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md) · [Research and design credits](docs/references.md)

An independent community instrument. Not affiliated with or supported by Akai Professional or inMusic.
