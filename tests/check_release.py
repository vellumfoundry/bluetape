"""Check the actual SDK build, including links from skins to parameters and art."""

import json
from pathlib import Path
import re
import struct
import xml.etree.ElementTree as ET


def check(condition, message):
    if not condition:
        raise SystemExit(message)


def read_json(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def png_size(path):
    data = path.read_bytes()
    check(data[:8] == b"\x89PNG\r\n\x1a\n", f"Invalid PNG: {path}")
    return struct.unpack(">II", data[16:24])


folder = Path("build/Vellum - VST - BT Sampler")
manifest = read_json(folder / "plugin.json")
info = read_json("build/description.json")
check(manifest == read_json("plugin.json"), "Stale built manifest")
check(manifest["name"] == info["name"] == "BT Sampler", "Plugin name changed")
check(manifest["manufacturer"] == info["vendor"] == "Vellum", "Manufacturer changed")
check("BlueTape" in manifest["description"], "Missing BlueTape product name")
check(
    manifest["uid"] == "VQ6E" and info["uniqueId"] == int.from_bytes(b"VQ6E", "big"),
    "UID changed",
)
check(
    ET.parse(folder / "version.xml").findtext("version") == manifest["version"] + ".0",
    "Version XML mismatch",
)
check(
    info["version"] == int(manifest["version"].replace(".", "") + "0"),
    "Binary version mismatch",
)
check(
    len(info["programs"]) == 7 and info["programs"][1]["name"] == "12-Bit Crunch",
    "Check presets",
)

ids = [p["id"] for p in info["params"]]
frozen = Path("tests/parameter_ids.txt").read_text().splitlines()
check(
    len(ids) == len(set(ids)) and ids[: len(frozen)] == frozen,
    "Parameter IDs must be unique and append-only",
)
check(
    info["params"][113]["choices"] == ["External", "Internal"],
    "Drive choice compatibility",
)
check(
    info["params"][323]["choices"] == ["Chops", "Remote", "Drums"],
    "Pad mode compatibility",
)

skins = folder / "Plugin Skins"
page_data = read_json(skins / "TUI.json")["pageData"]
tabs = page_data["tabs"]
check(
    [t["tabName"] for t in tabs]
    == "SPEAKER CAPTURE SAMPLE SLICE EXPORT PRACTICE".split(),
    "Wrong tab order",
)
defs = {
    item["key"]: item["value"]
    for item in page_data["componentDefinitions"]["localComponentDefinitions"]
}
for key, definition in defs.items():
    for child in definition["componentsData"]:
        cd = child["componentData"]
        if cd["type"] == "Knob" and cd["data"].get("knobType") == "ValueSlider":
            bx, by, _, _ = map(int, child["bounds"]["bounds"].split())
            check(
                (bx, by) == (0, 0),
                f"ValueSlider must start at 0 0 for MPC OS 3.11: {key}",
            )
for tab in tabs:
    items = tab["componentDefinition"]["componentsData"]
    # The BlueTape engraving ends at x=1062. Practice uses this space for transport.
    captions = [i for i in items if i["componentData"]["name"] == "subtitle"]
    name = tab["tabName"]
    if name == "PRACTICE":
        check(not captions, "Practice must keep its own header")
    else:
        check(len(captions) == 1, f"Expected one page caption on {name}")
        caption = captions[0]
        x, _, w, _ = map(int, caption["bounds"]["bounds"].split())
        check(
            caption["componentData"]["data"]["handleName"] == f"WithName[{name}]/Parameter 0"
            and x >= 1062 and x + w <= 1160,
            f"Check page name between BlueTape engraving and status lamp on {name}",
        )
    for idx, item in enumerate(items):
        cd = item["componentData"]
        kind = cd["type"]
        if kind == "Slider":
            continue
        bx, by, bw, bh = map(int, item["bounds"]["bounds"].split())
        if kind in defs:
            hit_rects = []
            for child in defs[kind]["componentsData"]:
                ck = child["componentData"]["type"]
                if ck in ("Button", "Knob") or (
                    ck == "Label" and defs[kind]["actions"]
                ):
                    cx, cy, cw, ch = map(int, child["bounds"]["bounds"].split())
                    hit_rects.append((bx + cx, by + cy, cw, ch))
        elif kind in ("Button", "Knob"):
            hit_rects = [(bx, by, bw, bh)]
        else:
            continue
        for rx, ry, rw, rh in hit_rects:
            for upper in items[idx + 1 :]:
                ux, uy, uw, uh = map(int, upper["bounds"]["bounds"].split())
                check(
                    not (
                        rx < ux + uw and rx + rw > ux and ry < uy + uh and ry + rh > uy
                    ),
                    f"Upper widget covers interactive control on {tab['tabName']}: {cd['name']} <- {upper['componentData']['name']}",
                )
ui = (skins / "TUI.json").read_text()
check(
    "SATA" not in ui and '10M"' not in ui, "Drive or history labels are device-specific"
)
for name in set(re.findall(r'"([^"]+\.png)"', ui)):
    check((skins / name).is_file(), f"Missing UI asset: {name}")
for i in re.findall(r"Parameter (\d+)", ui):
    check(int(i) < len(ids), f"Invalid UI parameter: {i}")

# Keep the two Practice readouts visible together. The second retains its old
# parameter ID to avoid shifting automation when opening existing projects.
practice = tabs[-1]["componentDefinition"]["componentsData"]
readouts = {}
for item in practice:
    cd = item["componentData"]
    if cd["type"] == "Label" and item["bounds"]["whenVisible"] == "Always":
        readouts[cd["data"].get("handleName")] = tuple(
            map(int, item["bounds"]["bounds"].split())
        )
tempo = readouts.get("Parameter 332")
length = readouts.get("Parameter 333")
check(
    tempo and length and tempo[1] == length[1] and tempo[0] + tempo[2] <= length[0],
    "Practice BPM and loop length must have separate, always-visible labels",
)
for tab in tabs:
    expected = {
        "SAMPLE": (385, 386),
        "SLICE": (385, 386),
        "EXPORT": (385, 386, 391, 392),
        "PRACTICE": (387, 388, 389, 390),
    }.get(tab["tabName"], ())
    hits = []
    for item in tab["componentDefinition"]["componentsData"]:
        cd = item["componentData"]
        if cd["type"] != "Button" or cd["data"].get("gestureBehaviour") != "Instant":
            continue
        _, _, w, h = map(int, item["bounds"]["bounds"].split())
        if min(w, h) >= 48:
            hits.extend(
                m["value"]
                for m in item["handle remapping"]["map"]
                if m["key"] == "Data"
            )
    for param in expected:
        check(
            hits.count(f"Parameter {param}") == 1,
            f"Missing one-tap arrow: {ids[param]}",
        )
check(
    png_size(skins / "browser_images/soundsmode.png") == (270, 110), "Browser tile size"
)
for tab in tabs:
    name = tab["tabName"].lower()
    check(png_size(skins / f"bg_{name}.png") == (1280, 628), f"Check {name} background")

links = read_json(skins / "Q-Links.json")
maps = links["Screen Mode Q-Links"]["map"]
check(links == read_json("skins/Q-Links.json"), "Stale built Q-Link map")
check(not list(skins.glob("Q-Links - *.json")), "Unverified device-specific Q-Link override")
check(len(maps) == len(tabs), "Expected exactly one Q-Link map per screen")
# Independent of the generator: check the physical rows in screen order.
# Unassigned slots matter too, especially next to destructive touch actions.
expected_rows = {
    "SPEAKER": ("master bass mid treble", "- - mon_mode rec_buf"),
    "CAPTURE": ("tape_pos - - -", "grab_bars bpm_mode grab_bpm -"),
    "SAMPLE": (
        "pitch fine sample_stem sample_stem_amt",
        "cutoff reso drive lofi",
        "attack decay sustain release",
    ),
    "SLICE": (
        "sl_start sl_end edit_slice grid_shift",
        "sl_pitch sl_level play_mode slice_zoom",
        "sl_rev sl_loop - -",
    ),
    "EXPORT": (
        "export_mode pad_audio_mode export_target -",
        "edit_slice target_pad export_choke -",
        "export_folder sample_stem - -",
    ),
    "PRACTICE": ("prac_speed prac_pitch prac_fine -", "prac_focus prac_focus_amt prac_pads -"),
}
for index, (tab, entry) in enumerate(zip(tabs, maps)):
    name = tab["tabName"]
    check(
        entry["Tab"] == tab["fnKeyIndex"] + 1 == index + 1
        and entry["SubTab"] == tab["fnKeySubIndex"] + 1 == 1
        and entry["Bank Direction"] == "RowTopDown",
        f"Wrong Q-Link bank for {name}",
    )
    rows = expected_rows[name]
    for r, first in enumerate((13, 9, 5, 1)):
        expected = rows[r].split() if r < len(rows) else ["-"] * 4
        actual = [entry["Q-Links"][f"Q-Link {n}"] for n in range(first, first + 4)]
        check(
            actual == [-1 if param == "-" else ids.index(param) for param in expected],
            f"{name} Q-Link row {r + 1}: expected {expected}, got indices {actual}",
        )

buttons = set(
    "bt_prev bt_play bt_next grab_now export_kit tap_tempo flip_pads normalize purge_buf "
    "jump_live new_kit_btn undo_pad play_slice prac_bm_set prac_export_loop prac_step_run "
    "prac_nudge_back prac_nudge_fwd prac_restart_btn tape_view_back tape_view_fwd".split()
)
for bank in [q["Q-Links"] for q in maps] + [links["Program Mode Q-Links"]]:
    for n in range(1, 17):
        i = bank[f"Q-Link {n}"]
        check(
            i == -1
            or (
                0 <= i < len(ids)
                and ids[i] not in buttons
                and not ids[i].startswith("rst_")
                and not ids[i].startswith("step_")
            ),
            f"Unsafe Q-Link assignment: {i}",
        )

for bits, machine in [(32, 40), (64, 183)]:
    name = manifest[f"file{bits}"]
    check(name == f"VST/bt-sampler-arm{bits}.so", "Changed library name")
    data = (folder / name).read_bytes()
    check(
        data[:6] == b"\x7fELF" + bytes([bits // 32, 1])
        and struct.unpack_from("<HH", data, 16) == (3, machine),
        f"Wrong ELF target: {name}",
    )
    check(b"VSTPluginMain\0" in data, f"No plugin entry point: {name}")

licenses = folder / "Content/licenses"
check(
    (licenses / "Vellum.txt").read_bytes() == Path("LICENSE").read_bytes(),
    "Missing project license",
)
for license_name in (
    "inMusic-MPC-Plugin-SDK-MIT",
    "google-libsbc-Apache-2.0",
    "signalsmith-linear-MIT",
    "signalsmith-stretch-MIT",
    "signalsmith-dsp-MIT",
    "THIRD_PARTY_NOTICES",
    "zig-MIT",
    "llvm-libcxx",
    "llvm-libcxxabi",
    "llvm-libunwind",
    "open-mpc-MIT",
):
    src_file = Path("Content/licenses", license_name + ".txt")
    dst_file = licenses / (license_name + ".txt")
    check(
        src_file.is_file()
        and dst_file.stat().st_size > 500
        and dst_file.read_bytes() == src_file.read_bytes(),
        f"Incomplete or mismatched license: {license_name}",
    )
check((folder / "Content/INSTALL.txt").is_file(), "Missing installation guide")
for path in folder.rglob("*"):
    if path.is_dir():
        continue
    rel = path.relative_to(folder)
    check(
        not path.is_symlink() and path.name not in {".DS_Store", "Thumbs.db"},
        f"Unexpected file: {rel}",
    )
    if rel.parts[0] == "Plugin Skins":
        source = Path("skins", *rel.parts[1:])
        check(
            source.is_file() and path.read_bytes() == source.read_bytes(),
            f"Stale skin: {rel}",
        )
    elif rel.parts[0] == "Content":
        check(path.suffix in {".md", ".txt"}, f"Unexpected content: {rel}")
    else:
        check(
            str(rel)
            in {"plugin.json", "version.xml", manifest["file32"], manifest["file64"]},
            f"Unexpected file: {rel}",
        )
    if path.suffix != ".png":
        data = path.read_bytes()
        check(
            b"/Users/" not in data and b".local\x00" not in data,
            f"Local machine reference: {rel}",
        )
        check(b"\xe2\x80\x94" not in data, f"Check punctuation: {rel}")
print(
    f"PASS: {len(ids)} parameters, {len(tabs)} tabs, Q-Links, artwork, manifests, ARM libraries and notices"
)
