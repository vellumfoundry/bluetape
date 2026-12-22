# References and acknowledgments

These are sources for the ideas, methods and interfaces used in BlueTape. A citation does not mean the authors' software is bundled or that they endorse this project. For code included in the plugin, see the [third-party notices](../THIRD_PARTY_NOTICES.md).

## Tempo, beats and downbeats

[beat_tracker.h](../src/dsp/beat_tracker.h) combines several approaches. [bpm_detector.h](../src/bpm_detector.h) uses the resulting beat grid to place a capture.

- **Onsets.** Sebastian Böck and Gerhard Widmer, [Maximum Filter Vibrato Suppression for Onset Detection](https://www.dafx.de/paper-archive/details/0oee-99Z88WL7pSo749gcA) (DAFx, 2013). SuperFlux compares spectral energy with a frequency-local maximum to reduce false attacks caused by vibrato.
- **Rhythmic accents.** A. P. Klapuri, A. J. Eronen and J. T. Astola, [Analysis of the Meter of Acoustic Musical Signals](https://doi.org/10.1109/TSA.2005.854090) (2006). BlueTape groups onset evidence into four frequency ranges.
- **Tempo candidates.** Geoffroy Peeters, [Time Variable Tempo Detection and Beat Marking](https://researchportal.ip-paris.fr/en/publications/time-variable-tempo-detection-and-beat-marking/) (ICMC, 2005), and Peter Grosche and Meinard Müller, [Tempogram Toolbox: MATLAB Implementations for Tempo and Pulse Analysis of Music Recordings](https://ismir2011.ismir.net/latebreaking/LB-11.pdf) (ISMIR, 2011). Fourier and autocorrelation estimates provide complementary evidence for the pulse.
- **Pulse alignment.** Graham Percival and George Tzanetakis, [Streamlined Tempo Estimation Based on Autocorrelation and Cross-correlation With Pulses](https://doi.org/10.1109/TASLP.2014.2348916) (2014). The tracker checks how well candidate pulse trains line up with detected attacks.
- **Beat sequence.** Daniel P. W. Ellis, [Beat Tracking by Dynamic Programming](https://doi.org/10.1080/09298210701653344) (2007). The tracker balances onset strength against consistency of the beat interval.
- **Downbeats.** Matthew E. P. Davies and Mark D. Plumbley, [A Spectral Difference Approach to Downbeat Extraction in Musical Audio](https://doi.org/10.5281/zenodo.39608) (EUSIPCO, 2006). BlueTape uses beat-synchronous changes in harmony and bass along with drum accents and repetition to estimate beat one.

## Instrument focus, key and chords

[stem_focus.h](../src/dsp/stem_focus.h) combines stereo position, harmonic/percussive masks and frequency weighting. These are estimates from the mix, not isolated studio stems.

- Carlos Avendaño, [Frequency-Domain Source Identification and Manipulation in Stereo Mixes for Enhancement, Suppression and Re-Panning Applications](https://doi.org/10.1109/ASPAA.2003.1285818) (WASPAA, 2003). The stereo mask uses similarity between the left and right channels in each frequency bin.
- Derry FitzGerald, [Harmonic/Percussive Separation Using Median Filtering](https://www.dafx.de/paper-archive/details/DsmIVcydPX66AuaqEmKyTQ) (DAFx, 2010). BlueTape uses a causal time median and a frequency median to distinguish sustained and percussive energy.

[key_chord_detector.h](../src/dsp/key_chord_detector.h) compares pitch-class energy against major and minor profiles, then scores chord templates over beat intervals. The detector blends normalized profile families (55% Temperley-style, 45% Krumhansl-style) and adjusts the minor profiles. Its weights are not exact reproductions of the published tables.

- **Probe-tone measurements:** Carol L. Krumhansl and Edward J. Kessler, [Tracing the Dynamic Changes in Perceived Tonal Organization in a Spatial Representation of Musical Keys](https://doi.org/10.1037/0033-295X.89.4.334) (1982).
- **Krumhansl-Schmuckler key finding:** Carol L. Krumhansl, *Cognitive Foundations of Musical Pitch* (Oxford University Press, 1990). The algorithm and the earlier Krumhansl-Kessler measurements have distinct credits.
- **Revised key profiles:** David Temperley, [What's Key for Key? The Krumhansl-Schmuckler Key-Finding Algorithm Reconsidered](https://doi.org/10.2307/40285812) (1999), and *Music and Probability* (MIT Press, 2007), table 6.1.

## Tone and practice

- The inMusic SDK's `dsp/biquad.h` credits Robert Bristow-Johnson's [Audio EQ Cookbook](https://www.w3.org/TR/audio-eq-cookbook/). Its `dsp/svf.h` credits Andy Simper of Cytomic for the [state variable filter design](https://cytomic.com/technical-papers/). BlueTape uses the biquads for speaker EQ and cascades state variable filters for the [sample effects](../src/sample_fx.h).
- The sound of classic 12-bit samplers such as the Akai S950 inspired the lo-fi and low-pass controls. The [practice drum kit](../src/dsp/practice_drums.h) synthesizes its sounds.
- [practice_trainer.h](../src/dsp/practice_trainer.h) credits Benny Greb and Victor Wooten for silent-bar timing exercises, Anytune for progressive tempo practice and Melodics for pad-timing feedback. These are design influences, not a list of controls enabled in every release.

## Bluetooth and transport

- [RFC 3550](https://www.rfc-editor.org/rfc/rfc3550), especially sections 5.1 and 6.4.1, describes RTP headers and the interarrival jitter estimate used in [bt_audio_pipeline.h](../src/dsp/bt_audio_pipeline.h). The Bluetooth SIG's [Advanced Audio Distribution Profile (A2DP)](https://www.bluetooth.com/specifications/specs/advanced-audio-distribution-profile-1-3-2/) defines SBC negotiation and payload framing.
- [bt_a2dp.h](../src/bt_a2dp.h) uses the device's [BlueZ D-Bus interfaces](https://bluez.readthedocs.io/en/latest/media-api/) for media endpoints, transport and playback control. [dbus_client.h](../src/dbus_client.h) handles the [D-Bus wire protocol](https://dbus.freedesktop.org/doc/dbus-specification.html) directly over a Unix socket. Audio decoding uses [Google libsbc](../src/libsbc/README.md).

## Tools, artwork and community

- Thanks to inMusic for the [MPC Plugin SDK](https://github.com/inmusic-software/mpc-plugin-builder-sdk/tree/v1.2) and to sd88me and the [Open MPC contributors](https://github.com/open-mpc/mpc-vst-plugins) for packaging tools, catalog guidance and device documentation. The [Open MPC repository license](https://github.com/open-mpc/mpc-vst-plugins/blob/d4340b735928a45df1495158c3c875bf51b01114/LICENSE) is MIT with separate terms for identified third-party files. It does not license the plugins in the catalog.
- The [skin generator](../skin-src/make_skin.py) and [art renderer](../skin-src/render_vellum_art.swift) combine backplates made with Google's Nano Banana image model, a knob filmstrip shared with Vellum Bass and controls drawn for BlueTape. Font names refer to host or build-system fonts; the skin does not ship font files.
- The cassette illustration, [BlueTape lettering](../skin-src/assets/BlueTape.svg) and [Vellum badge](../skin-src/assets/vellum_badge.png) were drawn for [Vellum Foundry](https://github.com/vellumfoundry). The three stripes on the faceplate match the inks on the [cassette label](img/bluetape.png). The [browser tile](../skins/browser_images/soundsmode.png) uses a separate layout for its 270 × 110 display.
