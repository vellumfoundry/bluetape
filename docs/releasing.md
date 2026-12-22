# Release checklist

Use **Vellum BlueTape** for the release title and **BlueTape** for the artwork. The MPC still registers **BT Sampler** by **Vellum**. Keep the folder `Vellum - VST - BT Sampler`, UID `VQ6E`, library names and existing parameter order unchanged. The proposed Open MPC ID is `vellum-bt-sampler`. Check its availability before submitting. It becomes permanent.

## Prepare a candidate

1. Use a public-facing Git identity and review history, file metadata, artwork rights and notices before the first push. Do not include development notes, device captures containing private names, project audio or SDK caches.
2. Check the version in `plugin.json`, `makeInfo()`, README and changelog. Review the [credits](../THIRD_PARTY_NOTICES.md) and binary notices. Check any new code, fonts and artwork for redistribution rights.
3. Build from a clean checkout using [the contributor instructions](../CONTRIBUTING.md). Run `python3 scripts/test_arm.py --stress` with Docker. Review the host reports and SDK warnings. Check small text and touch targets on hardware.
4. Run **Build and check MPC downloads** in GitHub Actions on the release commit. It builds the manual zip, then uses the pinned [Open MPC tools](https://github.com/open-mpc/mpc-vst-plugins/tree/d4340b735928a45df1495158c3c875bf51b01114/tools) to produce and check single-CPU packages from that same zip. It does not publish anything.
5. Download and unpack the workflow artifact. Check `SHA256SUMS` with `shasum -a 256 -c SHA256SUMS` or `sha256sum -c SHA256SUMS`. The three individual zips and the checksum file are release assets. Do not publish the workflow artifact wrapper.

For local catalog preparation, check out `open-mpc/mpc-vst-plugins` at the revision in `scripts/catalog.py` under `build/open-mpc/`. Run `python3 scripts/catalog.py --repo OWNER/REPOSITORY` with the actual GitHub repository. The checker compares the libraries, skin, installation notes and licenses with the manual download. `Exports` is marked as user data. Review any tool updates against current Open MPC requirements before changing the pin.

## Verify and publish

- Create a **draft** GitHub release from the exact tested commit. For 3.4.0 use tag `v3.4.0`. Put the `bluetape-3.4.0-mpc-sdk.zip` link first, followed by the short [install instructions](../README.md). The other two archives are for the catalog. Do not tell users to run scripts on their MPC.
- Download the draft, verify the checksums again and follow the [hardware checklist](testing.md). Keep the actual screenshots separate from rendered previews. Use a clean demo, crop out the viewer and OS chrome, and check every label and filename. Do not claim a model passed based on the simulator.
- Record confirmed hardware tests in [`tested.json`](../tested.json) on the default branch. Each entry needs `id`, `version`, `device`, `firmware` and `date` (`YYYY-MM-DD`). Include `(Gen2)` in the `device` string for Gen2 hardware. Record the OS shown on the MPC, not a kernel version. Publish only the reviewed assets.

## Open MPC

Follow the current [catalog instructions](https://github.com/open-mpc/mpc-vst-plugins/blob/main/catalog/README.md) and [review criteria](https://github.com/open-mpc/mpc-vst-plugins/blob/main/docs/CATALOG_REVIEW.md). A public repository, license and published release are separate from catalog approval.

Submit one entry at `catalog/plugins/vellum-bt-sampler.json`. Use the actual `owner/repository`, author `Vellum`, kind `instrument`, license `MIT` and minimum OS `3.10.1`. Check the current style and tag vocabulary. Link to a raw PNG pinned to a release tag or commit. Include both archive hashes and checker output in the submission.

Suggested catalog summary:

> BlueTape streams music from your phone to your MPC over Bluetooth. Grab a sample, chop it to pads or slow down a loop.

The checker flags `connect`, `recv`, `send` and `socket` for maintainer review. Explain that the plugin uses a local `AF_UNIX` socket to the system D-Bus and a Bluetooth audio transport provided by BlueZ. It does not use the internet or launch programs. Link to [the client](../src/dbus_client.h), [receiver](../src/bt_a2dp.h), [export code](../src/wav_export.h) and [privacy note](../SECURITY.md). Disclose that exports can write to a drive outside the plugin folder.
