#!/usr/bin/env python3
"""make_skin.py - Vellum BlueTape skin generator (Nano Banana Hybrid).

Composites Nano Banana's photorealistic 2D empty-bay hardware backplates (nb_bg_*.jpg)
with pixel-exact MPC TUI.json controls, matte-charcoal sculpted keycaps, unified recessed
radio console switches, 21-tick radial knob scales, and the interactive 4x4 MPC Pad Bank Map.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.dirname(HERE)
SDK = os.environ.get("MPC_SDK", os.path.join(PROJECT, ".sdk"))
TOOLS = os.path.join(SDK, "tools")
if not os.path.isfile(os.path.join(TOOLS, "gen_ui.py")):
    sys.exit(
        "Run python3 scripts/build.py first or set MPC_SDK to the SDK v1.2 checkout."
    )
ASSETS_DIR = os.path.join(HERE, "assets")
sys.path.insert(0, TOOLS)
import gen_ui as G  # noqa: E402

TAB_W, TAB_H = 1280, 628
COL_X = [60, 360, 662, 964]
SLOT_W = 252
SAMPLE_LAST_W = 196  # Leave the ON/OFF switch outside the fourth knob and focus ring.
SAMPLE_LAST_X = 1138 - SAMPLE_LAST_W

# Shared Vellum Palette (AARRGGBB for MPC TUI)
GOLD = "ffefd082"  # 22k gold foil control legends
CHAMPAGNE = "ffd9bc7c"  # secondary captions & artist/subtitles
AMBER = "ffffc658"  # illuminated amber values & readouts
CYAN = "ff4ce2f0"  # Bluetooth track / Export file / Start marker / Active Slice accent
FOCUS = "fff5ecd6"  # pale parchment-ivory focus ring


def text_style(colour, height, font, style, just):
    if height < 22:
        raise ValueError("MPC text below 22 px")
    return G.obj(
        ("version", 1),
        (
            "font",
            G.obj(
                ("version", 1),
                ("name", font),
                ("style", style),
                ("height", float(height)),
            ),
        ),
        ("colour", colour),
        ("justification", just),
        ("case", "Original"),
    )


def label_data(
    text_type,
    colour,
    height,
    font="Roboto",
    style="Bold",
    just="horizontallyCentred verticallyCentred",
    handle="Data",
    text=None,
):
    pairs = [
        ("version", 1),
        ("textStyle", text_style(colour, height, font, style, just)),
        ("type", text_type),
        ("handleName", handle),
    ]
    if text is not None:
        pairs.append(("text", text))
    return G.Obj(pairs)


def selector(bounds, colour, height=23.0):
    # ValueSlider is the SDK's draggable text knob. A Label alone only displays
    # the choice and the etched arrows would not respond to a horizontal swipe.
    style = text_style(
        colour,
        height,
        "Titillium Web",
        "SemiBold",
        "horizontallyCentred verticallyCentred",
    )
    data = G.obj(
        ("version", 4),
        ("knobType", "ValueSlider"),
        ("textStyle", style),
        ("dragOrientation", "Horizontal"),
        ("handleName", "Data"),
    )
    return G.entry("value", "Knob", data, bounds, "No", "Show", "Always")


def display_handle(p):
    # Several custom displays already include their units (e.g. Sample Pitch).
    unit = p["label"]
    handle = "Parameter %d" % p["index"]
    if not unit or p["display"].endswith(unit):
        return handle
    return "WithSuffix[%s]/%s" % (unit if unit == "%" else " " + unit, handle)


def fixed_text(
    name,
    text,
    bounds,
    colour=GOLD,
    height=22.0,
    font="Roboto",
    style="Bold",
    just="horizontallyCentred verticallyCentred",
):
    return G.entry(
        name,
        "Label",
        label_data(
            "Name",
            colour,
            height,
            font,
            style,
            just,
            handle="WithName[%s]/Parameter 0" % text,
        ),
        "%g %g %g %g" % bounds,
        "No",
        "Show",
        "Always",
    )


def focus_rect(w, h):
    return G.entry(
        "focus",
        "Focus",
        G.obj(
            ("version", 1),
            ("backgroundColour", "10f5ecd6"),
            ("outlineColour", FOCUS),
            ("backgroundInset", 2.0),
            ("outlineThickness", 1.5),
        ),
        "0 0 %d %d" % (w, h),
        "No",
        "Show",
        "WhenFocussed",
    )


# Named baked-text pushbutton specs: (comp_name, png_base, is_action, slot_w, slot_h, bw, bh, by)
PUSHBUTTONS = [
    ("btnBt", "btn_bt", False, 252, 100, 240, 86, 7),
    ("btnPair", "btn_pair", False, 252, 100, 240, 86, 7),
    ("btnRecBuf", "btn_recbuf", False, 252, 100, 240, 86, 7),
    ("btnPrevWide", "btn_prev", True, 356, 80, 350, 74, 3),
    ("btnPlayHero", "btn_play", True, 436, 80, 430, 78, 1),
    ("btnNextWide", "btn_next", True, 356, 80, 350, 74, 3),
    ("btnAud", "btn_aud", False, 252, 104, 240, 84, 10),
    ("btnGrab", "btn_grab", True, 252, 104, 240, 84, 10),
    ("btnLive", "btn_live", True, 252, 104, 240, 84, 10),
    ("btnTap", "btn_tap", True, 252, 104, 240, 84, 10),
    ("btnFlip", "btn_flip", True, 252, 104, 240, 84, 10),
    ("btnRev", "btn_rev", False, 252, 92, 240, 78, 7),
    ("btnLoop", "btn_loop", False, 252, 92, 240, 78, 7),
    ("btnPlaySl", "btn_playsl", True, 252, 92, 240, 78, 7),
    ("btnNorm", "btn_norm", True, 252, 92, 240, 78, 7),
    ("btnExportWide", "btn_export", True, 348, 104, 344, 86, 9),
    ("btnPurge", "btn_purge", True, 200, 64, 200, 64, 0),
    ("btnUndo", "btn_undo", True, 162, 62, 162, 62, 0),
    ("btnNewKit", "btn_newkit", True, 162, 62, 162, 62, 0),
    ("btnPracExp", "btn_prac_exp", True, 252, 92, 240, 64, 14),
    ("btnPracPlay", "btn_prac_play", False, 252, 70, 252, 70, 0),
    ("btnPracBack", "btn_prac_back", True, 122, 52, 122, 52, 0),
    ("btnPracRst", "btn_prac_rst", True, 252, 52, 252, 52, 0),
    ("btnPracFwd", "btn_prac_fwd", True, 122, 52, 122, 52, 0),
    ("btnVPanL", "btn_vpan_l", True, 56, 50, 56, 50, 0),
    ("btnVPanR", "btn_vpan_r", True, 56, 50, 56, 50, 0),
    ("btnBmSet", "btn_bmset", False, 252, 92, 240, 62, 15),
    ("btnRowPwr", "btn_row_pwr", False, 66, 66, 66, 66, 0),
    ("btnSmplPlay", "btn_smpl_play", False, 228, 66, 228, 66, 0),
    ("btnCfmOk", "btn_cfm_ok", True, 120, 62, 120, 62, 0),
]

ACTION_COMPONENTS = {name for name, _base, is_action, *_ in PUSHBUTTONS if is_action}
MAPPED_SWITCHES = {
    "Rec Buffer": "btnRecBuf",
    "Slice Rev": "btnRev",
    "Slice Loop": "btnLoop",
}
# Set BM arms an overwrite. The three reslice controls call resetAllSliceEdits()
# on change. Keep them out of both Q-Link maps even if the host says automatable.
TOUCH_ONLY = {
    "Set BM",
    "Bookmark",
    "Slice Mode",
    "Slices",
    "Sense",
    "BT Active",
    "Pair Mode",
    "Audition",
}

# Behind-button 2-frame FilmStrip pulse halo map: comp_name -> (pulse_param_name, halo_png, halo_w, halo_h, halo_by)
PULSE_HALOS = {
    "btnGrab": ("Pulse Grab", "btn_pulse_grab.png", 248, 84, 10),
    "btnLive": ("Pulse Live", "btn_pulse_cap_cyan.png", 248, 84, 10),
    "btnTap": ("Pulse Tap", "btn_pulse_cap_cyan.png", 248, 84, 10),
    "btnFlip": ("Pulse Flip", "btn_pulse_cap_gold.png", 248, 84, 10),
    "btnPlaySl": ("Pulse Play Slice", "btn_pulse_sl_cyan.png", 248, 78, 7),
    "btnNorm": ("Pulse Norm", "btn_pulse_sl_gold.png", 248, 78, 7),
    "btnExportWide": ("Pulse Export", "btn_pulse_export.png", 348, 86, 9),
    "btnPrevWide": ("Pulse Prev", "btn_pulse_tr_wide.png", 356, 74, 3),
    "btnPlayHero": ("Pulse Play", "btn_pulse_tr_hero.png", 436, 78, 1),
    "btnNextWide": ("Pulse Next", "btn_pulse_tr_wide.png", 356, 74, 3),
}

# Named baked-text radio group specs: (comp_name, prefix, n, seg_w, seg_h, gap, slot_w, slot_h, by)
RADIOS = [
    ("radMonBig", "rad_mon", 3, 78, 52, 2, 252, 100, 33),
    ("radEMode", "rad_emode", 3, 78, 52, 2, 248, 104, 33),
    ("radTarget", "rad_target", 3, 78, 52, 2, 248, 104, 33),
    ("radPadAud", "rad_padaud", 2, 118, 52, 2, 248, 104, 33),
    ("radChoke", "rad_choke", 2, 118, 52, 2, 248, 104, 33),
    ("radFolder", "rad_folder", 2, 84, 52, 2, 188, 104, 33),
    ("radBars", "rad_bars", 5, 48, 52, 1, 252, 104, 33),
    ("radBpm", "rad_bpm", 3, 78, 52, 2, 252, 104, 33),
    ("radSlMd", "rad_slmd", 3, 78, 52, 2, 252, 104, 33),
    ("radSlc", "rad_slc", 4, 58, 52, 2, 252, 104, 33),
    ("radPlay", "rad_play", 3, 78, 52, 2, 252, 94, 31),
    ("radSView", "rad_sview", 2, 118, 52, 2, 252, 94, 31),
    ("radZoom", "rad_zoom", 3, 72, 50, 3, 222, 50, 0),
    ("radBank", "rad_bank", 4, 52, 50, 2, 214, 50, 0),
]

HORIZ_KNOB_COMPS = ("vbKnobHoriz", "vbKnobHorizBi", "vbKnobHorizCyan", "vbKnobHorizRst")
HORIZ_SL_KNOB_COMPS = (
    "vbKnobSlHoriz",
    "vbKnobSlHorizRst",
    "vbKnobSlHorizBi",
    "vbKnobSlHorizCyan",
    "vbKnobSlHorizBiRst",
    "vbKnobPracHoriz",
    "vbKnobPracHorizBi",
)
# MPC OS 3.11 applies a ValueSlider child's (x, y) offset twice when drawing text,
# so each LCD selector places its component at the center glass rect with a "0 0 W H" child,
# flanked by two non-overlapping 48 px finger-sized Button hit zones over the arrow caps.
STEP_CAP_W = 48
LCD_SEL_OFFSETS = {
    "vbLcdStemExp": (0, 31, 206, 54),
    "vbLcdSmplCyan": (13, 34, 226, 50),
    "vbLcdStepCyan": (13, 32, 226, 50),
    "vbLcdStepAmber": (13, 32, 226, 50),
}
LCD_SEL_COMPS = tuple(LCD_SEL_OFFSETS.keys())
LCD_STEP_PAIRS = {
    "Sample Stem": ("Sample Stem Prev", "Sample Stem Next"),
    "Stem Focus": ("Prac Stem Prev", "Prac Stem Next"),
    "Pad Mode": ("Prac Pad Prev", "Prac Pad Next"),
    "Export Path": ("Export Path Prev", "Export Path Next"),
}


def add_lcd_step_buttons(kids, params, pname, x, y, w, h):
    pair = LCD_STEP_PAIRS.get(pname)
    if not pair:
        return
    prev_name, next_name = pair
    hit_png = "btn_step_hit_%d.png" % h
    if prev_name in params:
        kids.append(
            G.entry(
                prev_name,
                "Button",
                G.button_data(hit_png, hit_png, 1, 1),
                "%d %d %d %d" % (x, y, STEP_CAP_W, h),
                "No",
                "Show",
                "Always",
                remap=[("Data", "Parameter %d" % params[prev_name]["index"])],
            )
        )
    if next_name in params:
        kids.append(
            G.entry(
                next_name,
                "Button",
                G.button_data(hit_png, hit_png, 1, 1),
                "%d %d %d %d" % (x + w - STEP_CAP_W, y, STEP_CAP_W, h),
                "No",
                "Show",
                "Always",
                remap=[("Data", "Parameter %d" % params[next_name]["index"])],
            )
        )


# Double-tap any continuous/bipolar knob -> Toggle Switch on its hidden Rst param -> snaps back to true default!
KNOB_RESET_MAP = {
    "Master": "Rst Master",
    "Bass": "Rst Bass",
    "Mid": "Rst Mid",
    "Treble": "Rst Treble",
    "Tape Pos": "Rst Tape Pos",
    "Grab BPM": "Rst Grab BPM",
    "Sense": "Rst Sense",
    "Grid Shift": "Rst Grid Shift",
    "Slice Pitch": "Rst Slice Pitch",
    "Slice Level": "Rst Slice Level",
    "Stem Focus": "Rst Stem Focus",
    "Speed": "Rst Speed",
    "Pitch": "Rst Pitch",
    "Fine Tune": "Rst Fine Tune",
    "Focus Amt": "Rst Focus Amt",
    "Click Lvl": "Rst Click Lvl",
    "Sample Pitch": "Rst Sample Pitch",
    "Sample Fine": "Rst Sample Fine",
    "Stem Amt": "Rst Stem Amt",
    "Cutoff": "Rst Cutoff",
    "Reso": "Rst Reso",
    "Drive": "Rst Drive",
    "Lo-Fi": "Rst Lo-Fi",
    "Attack": "Rst Attack",
    "Decay": "Rst Decay",
    "Sustain": "Rst Sustain",
    "Release": "Rst Release",
}


def knob_reset_actions(overlay_name):
    return [
        G.action("Mouse Down", "Q-Link", "Data"),
        G.action("Double Click", "Toggle Switch", "Reset"),
        G.action("Enter Pressed", "Show Overlay", "Data", overlay_name),
    ]


def build_components():
    defs = []
    switch_actions = G.control_actions("knob overlay", double_click=False)

    # 1. 78x78 hero rotary knobs, with clearance for the top tick and value.
    for cname, overlay in (
        ("vbKnobBig", "knob overlay"),
        ("vbKnobBigBi", "knob overlay bipolar"),
    ):
        kids = [
            focus_rect(SLOT_W, 132),
            G.entry(
                "knob",
                "Knob",
                G.knob_filmstrip_data("knob_vellum_big.png", 127),
                "87 30 78 78",
                "No",
                "Show",
                "Always",
            ),
            G.entry(
                "value",
                "Label",
                label_data(
                    "Value", AMBER, 22, "Titillium Web", "SemiBold", handle="Display"
                ),
                "4 109 244 22",
                "No",
                "Show",
                "Always",
            ),
        ]
        defs.append(
            (
                cname,
                G.component_definition(knob_reset_actions(overlay), kids, "00000000"),
            )
        )

    # 2. Vellum 68x68 Horizontal Knob + Stacked Value (CAPTURE & EXPORT, slot 252/248 x 104)
    for cname, overlay, vcol, has_rst in (
        ("vbKnobHoriz", "knob overlay", AMBER, False),
        ("vbKnobHorizRst", "knob overlay", AMBER, True),
        ("vbKnobSense", "knob overlay", AMBER, True),
        ("vbKnobHorizCyan", "knob overlay", CYAN, False),
    ):
        kids = [
            focus_rect(248, 104),
            G.entry(
                "knob",
                "Knob",
                G.knob_filmstrip_data("knob_vellum_med.png", 127),
                "16 18 68 68",
                "No",
                "Show",
                "Always",
            ),
            G.entry(
                "value",
                "Label",
                label_data(
                    "Value",
                    vcol,
                    23.0,
                    "Titillium Web",
                    "SemiBold",
                    "left verticallyCentred",
                    "Display",
                ),
                "98 48 144 34",
                "No",
                "Show",
                "Always",
            ),
        ]
        acts = knob_reset_actions(overlay) if has_rst else G.control_actions(overlay)
        if cname == "vbKnobSense":
            acts = [G.action("Double Click", "Toggle Switch", "Reset")]
        defs.append((cname, G.component_definition(acts, kids, "00000000")))

    # 3. Vellum 64x64 Horizontal Knob + Stacked Value (SAMPLE & SLICE 94px rows!)
    for cname, overlay, vcol, has_rst, fw, vw in (
        ("vbKnobSlHoriz", "knob overlay", AMBER, False, SLOT_W, 150),
        ("vbKnobSlHorizRst", "knob overlay", AMBER, True, SLOT_W, 150),
        (
            "vbKnobSlCompactRst",
            "knob overlay",
            AMBER,
            True,
            SAMPLE_LAST_W,
            SAMPLE_LAST_W - 98,
        ),
        ("vbKnobSlHorizBi", "knob overlay bipolar", AMBER, False, SLOT_W, 150),
        ("vbKnobSlHorizBiRst", "knob overlay bipolar", AMBER, True, SLOT_W, 150),
        ("vbKnobSlHorizCyan", "knob overlay", CYAN, False, SLOT_W, 150),
    ):
        kids = [
            focus_rect(fw, 94),
            G.entry(
                "knob",
                "Knob",
                G.knob_filmstrip_data("knob_vellum_sl.png", 127),
                "16 15 64 64",
                "No",
                "Show",
                "Always",
            ),
            G.entry(
                "value",
                "Label",
                label_data(
                    "Value",
                    vcol,
                    23.0,
                    "Titillium Web",
                    "SemiBold",
                    "left verticallyCentred",
                    "Display",
                ),
                "94 43 %d 32" % vw,
                "No",
                "Show",
                "Always",
            ),
        ]
        acts = knob_reset_actions(overlay) if has_rst else G.control_actions(overlay)
        defs.append((cname, G.component_definition(acts, kids, "00000000")))

    # Pad Level controls both whole-sample audition and the pads after the FX.
    defs.append(
        (
            "vbPadLevel",
            G.component_definition(
                G.control_actions("knob overlay"),
                [
                    focus_rect(228, 78),
                    G.entry(
                        "knob",
                        "Knob",
                        G.knob_filmstrip_data("knob_vellum_sl.png", 127),
                        "12 7 64 64",
                        "No",
                        "Show",
                        "Always",
                    ),
                    fixed_text(
                        "level",
                        "PAD LEVEL",
                        (89, 9, 136, 25),
                        just="left verticallyCentred",
                    ),
                    G.entry(
                        "value",
                        "Label",
                        label_data(
                            "Value",
                            AMBER,
                            23,
                            "Titillium Web",
                            "SemiBold",
                            "left verticallyCentred",
                            "Display",
                        ),
                        "89 38 136 30",
                        "No",
                        "Show",
                        "Always",
                    ),
                ],
                "00000000",
            ),
        )
    )

    defs.append(
        (
            "vbLcdStemExp",
            G.component_definition(
                G.control_actions("knob overlay"),
                [
                    focus_rect(206 - 2 * STEP_CAP_W, 54),
                    selector("0 0 %d 54" % (206 - 2 * STEP_CAP_W), CYAN),
                ],
                "00000000",
            ),
        )
    )

    # Center LCD glass accepts horizontal swipes & double-tap dial; 36 px endcaps are real stepper buttons.
    defs.append(
        (
            "vbStemBadge",
            G.component_definition(
                G.control_actions("knob overlay"),
                [
                    focus_rect(236 - 2 * STEP_CAP_W, 48),
                    selector("0 0 %d 48" % (236 - 2 * STEP_CAP_W), CYAN),
                ],
                "00000000",
            ),
        )
    )

    # A tap switches drives. Drag the folder field, double-tap to open the dial, or tap either arrow cap.
    defs.append(
        (
            "vbExpDrivePill",
            G.component_definition(
                [G.action("Mouse Down", "Toggle Switch", "Data")],
                [
                    focus_rect(192, 48),
                    G.entry(
                        "value",
                        "Label",
                        label_data("Value", AMBER, 22, "Titillium Web", "SemiBold"),
                        "0 0 192 48",
                        "No",
                        "Show",
                        "Always",
                    ),
                ],
                "00000000",
            ),
        )
    )
    defs.append(
        (
            "vbExpPathPill",
            G.component_definition(
                G.control_actions("knob overlay"),
                [
                    focus_rect(192 - 2 * STEP_CAP_W, 48),
                    selector("0 0 %d 48" % (192 - 2 * STEP_CAP_W), CYAN, 22),
                ],
                "00000000",
            ),
        )
    )

    # Practice: horizontal knobs with double-tap reset.
    for cname, overlay in (
        ("vbKnobPracHoriz", "knob overlay"),
        ("vbKnobPracHorizBi", "knob overlay bipolar"),
    ):
        defs.append(
            (
                cname,
                G.component_definition(
                    knob_reset_actions(overlay),
                    [
                        focus_rect(SLOT_W, 92),
                        G.entry(
                            "knob",
                            "Knob",
                            G.knob_filmstrip_data("knob_vellum_sl.png", 127),
                            "16 14 64 64",
                            "No",
                            "Show",
                            "Always",
                        ),
                        G.entry(
                            "value",
                            "Label",
                            label_data(
                                "Value",
                                "fff4dfb4",
                                23,
                                "Titillium Web",
                                "SemiBold",
                                "left verticallyCentred",
                                "Display",
                            ),
                            "94 42 150 32",
                            "No",
                            "Show",
                            "Always",
                        ),
                    ],
                    "00000000",
                ),
            )
        )

    # Recessed Obsidian LCD Selector Windows (PRACTICE & SAMPLE)
    for cname, vcol in (
        ("vbLcdStepCyan", CYAN),
        ("vbLcdStepAmber", AMBER),
        ("vbLcdSmplCyan", CYAN),
    ):
        defs.append(
            (
                cname,
                G.component_definition(
                    G.control_actions("knob overlay"),
                    [
                        focus_rect(226 - 2 * STEP_CAP_W, 50),
                        selector("0 0 %d 50" % (226 - 2 * STEP_CAP_W), vcol),
                    ],
                    "00000000",
                ),
            )
        )

    # 4. Sculpted Matte-Charcoal & Brushed-Gold Pushbuttons
    for cname, base, is_action, sw, sh, bw, bh, by in PUSHBUTTONS:
        on_png = "%s_%s.png" % (base, "b" if is_action else "on")
        off_png = "%s_%s.png" % (base, "a" if is_action else "off")
        bx = (sw - bw) // 2
        # A receipt can only be dismissed. If the MPC ever leaves a hidden
        # button live, selecting step zero again cannot reopen a stale receipt.
        button = (
            G.button_data(off_png, on_png, 0, 2)
            if cname == "btnCfmOk"
            else G.button_data(on_png, off_png, 1, 1)
        )
        kids = [
            focus_rect(sw, sh),
            G.entry(
                "btn",
                "Button",
                button,
                "%d %d %d %d" % (bx, by, bw, bh),
                "No",
                "Show",
                "Always",
            ),
        ]
        acts = switch_actions if cname in MAPPED_SWITCHES.values() else []
        defs.append((cname, G.component_definition(acts, kids, "00000000")))

    # 5. Unified Recessed Console Segmented Radios
    for cname, prefix, n, seg_w, seg_h, gap, slot_w, slot_h, by in RADIOS:
        total_w = n * seg_w + (n - 1) * gap
        x0 = (slot_w - total_w) // 2
        kids = [focus_rect(slot_w, slot_h)] if slot_h >= 50 else []
        for i in range(n):
            bx = x0 + i * (seg_w + gap)
            kids.append(
                G.entry(
                    "seg %d" % i,
                    "Button",
                    G.button_data(
                        "%s_%d_on.png" % (prefix, i),
                        "%s_%d_off.png" % (prefix, i),
                        i,
                        n,
                    ),
                    "%d %d %d %d" % (bx, by, seg_w, seg_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
        acts = (
            []
            if cname in ("radSlMd", "radSlc", "radZoom", "radBank")
            else switch_actions
        )
        defs.append((cname, G.component_definition(acts, kids, "00000000")))

    defs.append(
        (
            "knob overlay",
            G.overlay_component("KnobOverlay", G.knob_overlay_data(False), "ff16100b"),
        )
    )
    defs.append(
        (
            "knob overlay bipolar",
            G.overlay_component("KnobOverlay", G.knob_overlay_data(True), "ff16100b"),
        )
    )
    return defs


PAGES = [
    {
        "name": "SPEAKER",
        "bg": "bg_speaker.png",
        "rows": [252, 403, 524],
        "slot_h": 100,
        "row_h": {0: 132, 1: 100, 2: 80},
        "controls": [
            (0, 0, "vbKnobBig", "Master", "MASTER"),
            (0, 1, "vbKnobBigBi", "Bass", "BASS"),
            (0, 2, "vbKnobBigBi", "Mid", "MID"),
            (0, 3, "vbKnobBigBi", "Treble", "TREBLE"),
            (1, 0, "btnBt", "BT Active", ""),
            (1, 1, "btnPair", "Pair Mode", ""),
            (1, 2, "radMonBig", "Mon Mode", "BT MONITOR"),
            (1, 3, "btnRecBuf", "Rec Buffer", ""),
            (2, 0, "btnPrevWide", "Prev Track", "", 58, 356),
            (2, 1, "btnPlayHero", "Play/Pause", "", 422, 436),
            (2, 2, "btnNextWide", "Next Track", "", 866, 356),
        ],
        "speaker_oled": True,
    },
    {
        "name": "CAPTURE",
        "bg": "bg_capture.png",
        "wave_grid": (448, 124, 8, 4, 98),  # x, y, bar width, gap, height
        "wave_prefix": "Tape",
        "wave_bars": 64,
        "wave_theme": "taupe",
        "wave_markers": "tape",
        "rows": [254, 379, 502],
        "slot_h": 104,
        "controls": [
            (0, 0, "vbKnobHoriz", "Tape Pos", "TAPE POS"),
            (0, 1, "btnAud", "Audition", ""),
            (0, 2, "btnGrab", "Grab Now", ""),
            (0, 3, "btnLive", "Jump Live", ""),
            (1, 0, "radBars", "Grab Bars", "GRAB BARS"),
            (1, 1, "radBpm", "BPM Mode", "BPM MODE"),
            (1, 2, "vbKnobHoriz", "Grab BPM", "BPM"),
            (1, 3, "btnTap", "Tap Tempo", ""),
            (2, 0, "radSlMd", "Slice Mode", "SLICE MODE"),
            (2, 1, "radSlc", "Slices", "SLICES"),
            (2, 2, "vbKnobHoriz", "Sense", "AUTO SENSE"),
            (2, 3, "btnFlip", "Flip Pads", ""),
        ],
        "wave_oled": True,
    },
    {
        "name": "SAMPLE",
        "bg": "bg_sample.png",
        "wave_grid": (341, 164, 6, 3, 112),
        "wave_prefix": "Wave",
        "wave_bars": 96,
        "wave_theme": "gold",
        "wave_markers": "sample",
        "rows": [313, 414, 517],
        "slot_h": 94,
        "row_h": {0: 94, 1: 94, 2: 94},
        "controls": [
            (0, 0, "vbKnobSlHorizBi", "Sample Pitch", "PITCH"),
            (0, 1, "vbKnobSlHorizBi", "Sample Fine", "FINE"),
            (0, 2, "vbLcdSmplCyan", "Sample Stem", "STEM FOCUS"),
            (
                0,
                3,
                "vbKnobSlHoriz",
                "Stem Amt",
                "STEM AMT",
                SAMPLE_LAST_X,
                SAMPLE_LAST_W,
            ),
            (1, 0, "vbKnobSlHoriz", "Cutoff", "CUTOFF"),
            (1, 1, "vbKnobSlHoriz", "Reso", "RESO"),
            (1, 2, "vbKnobSlHoriz", "Drive", "DRIVE"),
            (1, 3, "vbKnobSlHoriz", "Lo-Fi", "LO-FI", SAMPLE_LAST_X, SAMPLE_LAST_W),
            (2, 0, "vbKnobSlHoriz", "Attack", "ATTACK"),
            (2, 1, "vbKnobSlHoriz", "Decay", "DECAY"),
            (2, 2, "vbKnobSlHoriz", "Sustain", "SUSTAIN"),
            (2, 3, "vbKnobSlHoriz", "Release", "RELEASE", SAMPLE_LAST_X, SAMPLE_LAST_W),
        ],
        # Dedicated non-Q-Link row bypass toggles right of each bay (outside Q-Link range!)
        "row_toggles": [
            (0, "Sample Tone On", 1152, 327, 66, 66),
            (1, "Sample FX On", 1152, 428, 66, 66),
            (2, "Sample Env On", 1152, 531, 66, 66),
        ],
        "wave_oled": True,
    },
    {
        "name": "SLICE",
        "bg": "bg_slice.png",
        "wave_grid": (67, 178, 6, 6, 100),
        "wave_prefix": "Wave",
        "wave_bars": 96,
        "wave_theme": "gold",
        "wave_markers": "slice",
        "rows": [313, 414, 517],
        "slot_h": 94,
        "row_h": {0: 94, 1: 94, 2: 92},
        "controls": [
            (0, 0, "vbKnobSlHoriz", "Slice Start", "START"),
            (0, 1, "vbKnobSlHoriz", "Slice End", "END"),
            (0, 2, "vbKnobSlHorizCyan", "Slice #", "SLICE"),
            (0, 3, "vbKnobSlHorizBi", "Grid Shift", "GRID SHIFT"),
            (1, 0, "vbKnobSlHorizBi", "Slice Pitch", "PITCH"),
            (1, 1, "vbKnobSlHorizBi", "Slice Level", "LEVEL"),
            (1, 2, "radPlay", "Play Mode", "PLAY MODE"),
            (1, 3, "radSView", "Slice View", "VIEW"),
            (2, 0, "btnRev", "Slice Rev", ""),
            (2, 1, "btnLoop", "Slice Loop", ""),
            (2, 2, "btnPlaySl", "Play Slice", ""),
            (2, 3, "btnNorm", "Normalize", ""),
        ],
        "wave_oled": True,
    },
    {
        "name": "EXPORT",
        "bg": "bg_export.png",
        "rows": [251, 376, 502],
        "slot_h": 104,
        "controls": [
            (0, 0, "radEMode", "Export Mode", "SOURCE", 456, 248),
            (0, 1, "radPadAud", "Pad Audio", "PAD AUDIO", 718, 248),
            (0, 2, "radTarget", "Export Target", "TARGET", 982, 248),
            (1, 0, "vbKnobHorizCyan", "Slice #", "SLICE", 456, 248),
            (1, 1, "vbKnobHoriz", "Target Pad", "TARGET PAD", 718, 248),
            (1, 2, "radChoke", "Export Choke", "PAD CHOKE", 982, 248),
            (2, 0, "radFolder", "Export Folder", "FOLDER", 452, 188),
            (2, 1, "vbLcdStemExp", "Sample Stem", "STEM FOCUS", 656, 206),
            (2, 2, "btnExportWide", "Export Kit", "", 878, 348),
        ],
        "export_oled": True,
        "export_pad_map": True,
    },
    {
        "name": "PRACTICE",
        "bg": "bg_practice.png",
        "rows": [308, 412, 516],
        "slot_h": 92,
        "row_h": {0: 92, 1: 92, 2: 92},
        "controls": [
            (0, 0, "vbKnobPracHoriz", "Speed", "SPEED"),
            (0, 1, "vbKnobPracHorizBi", "Pitch", "PITCH"),
            (0, 2, "vbKnobPracHorizBi", "Fine Tune", "FINE TUNE"),
            (0, 3, "btnPracExp", "Export Loop", ""),
            (1, 0, "vbLcdStepCyan", "Stem Focus", "STEM FOCUS"),
            (1, 1, "vbKnobPracHoriz", "Focus Amt", "FOCUS AMT"),
            (1, 2, "vbLcdStepAmber", "Pad Mode", "PAD MODE"),
            (1, 3, "btnBmSet", "Set BM", ""),
        ],
        "practice_oled": True,
    },
]


def unpack_ctrl(ctrl):
    if len(ctrl) == 7:
        r, c, comp, pname, legend, sx, sw = ctrl
    else:
        r, c, comp, pname, legend = ctrl
        sx, sw = COL_X[c], SLOT_W
    return r, c, comp, pname, legend, sx, sw


def can_map(p):
    # Authorise persistent switches explicitly so new action buttons fail closed.
    return (
        p["automatable"]
        and p["name"] not in TOUCH_ONLY
        and (p["kind"] != "bool" or p["name"] in MAPPED_SWITCHES)
    )


def mapped_controls(page, params):
    for ctrl in page["controls"]:
        item = unpack_ctrl(ctrl)
        if item[2] not in ACTION_COMPONENTS and can_map(params[item[3]]):
            yield item


def qlink_rects(page, params):
    rects = []
    for row in range(4):
        items = [item for item in mapped_controls(page, params) if item[0] == row]
        if items and row < len(page["rows"]):
            x0 = min(it[5] for it in items) - 6
            x1 = max(it[5] + it[6] for it in items) + 6
            sh = page.get("row_h", {}).get(row, page["slot_h"])
            y0 = page["rows"][row] - 4
            rects.append("%d %d %d %d" % (x0, y0, x1 - x0, sh + 8))
        else:
            rects.append("0 0 0 0")
    return rects


def filmstrip_entry(name, png, bounds, param_idx, num_frames=2):
    return G.entry(
        name,
        "Image",
        G.obj(
            ("version", 2),
            ("imageType", "FilmStrip"),
            ("colour", "0"),
            ("image", png),
            ("numFrames", num_frames),
            ("handleName", "Parameter %d" % param_idx),
        ),
        bounds,
        "No",
        "Show",
        "Always",
    )


def tape_navigation(params, x, y):
    for name, component, dx, width in (
        ("View Pan Back", "btnVPanL", 0, 56),
        ("Tape Zoom", "radZoom", 62, 222),
        ("View Pan Fwd", "btnVPanR", 290, 56),
    ):
        yield G.entry(
            name,
            component,
            G.obj(("version", 1), ("handleName", "Data")),
            "%d %d %d 50" % (x + dx, y, width),
            "No",
            "Hide",
            "Always",
            remap=[("Data", "Parameter %d" % params[name]["index"])],
        )


def build_tab(page, params):
    kids = [
        G.entry(
            "background",
            "Image",
            G.obj(
                ("version", 2),
                ("imageType", "Regular"),
                ("colour", "0"),
                ("image", page["bg"]),
            ),
            "0 0 %d %d" % (TAB_W, TAB_H),
            "No",
            "Show",
            "Always",
        ),
    ]

    # PRACTICE has its own tempo and loop length readouts.
    if not page.get("practice_oled"):
        kids.append(
            fixed_text(
                "subtitle",
                page["name"],
                (1062, 32, 94, 36),
                CHAMPAGNE,
            )
        )
        if "Toast Active" in params:
            kids.append(
                filmstrip_entry(
                    "header toast glow",
                    "header_toast_glow.png",
                    "434 30 408 41",
                    params["Toast Active"]["index"],
                    2,
                )
            )
        if "Header Info" in params:
            kids.append(
                G.entry(
                    "header status val",
                    "Label",
                    label_data(
                        "Value",
                        AMBER,
                        24.0,
                        "Titillium Web",
                        "SemiBold",
                        "horizontallyCentred verticallyCentred",
                        handle="Parameter %d" % params["Header Info"]["index"],
                    ),
                    "436 31 404 39",
                    "No",
                    "Show",
                    "Always",
                )
            )

    if page.get("practice_oled"):
        # The separate length field stays visible even during a transport toast.
        for name, field, color, align, bounds in (
            ("prac hdr info", "Practice Hdr", CYAN, "left", "88 48 276 50"),
            ("prac length", "Loop Length", AMBER, "right", "368 48 130 50"),
        ):
            kids.append(
                G.entry(
                    name,
                    "Label",
                    label_data(
                        "Value",
                        color,
                        25.0,
                        "Roboto",
                        "Bold",
                        align + " verticallyCentred",
                        handle="Parameter %d" % params[field]["index"],
                    ),
                    bounds,
                    "No",
                    "Show",
                    "Always",
                )
            )
        kids.extend(tape_navigation(params, 512, 48))

        # 64 peaks with separate start, pan and end drag bands.
        p_nbars = 64
        p_bw, p_gap = 9, 3
        p_tot_w = p_nbars * p_bw + (p_nbars - 1) * p_gap  # 765 px
        p_sx = 70 + (800 - p_tot_w) // 2  # 87
        p_by, p_bh = 105, 162
        hl_x, hl_w = 82, 776
        p_start_pname = (
            "Prac Loop Start" if "Prac Loop Start" in params else "Tape Grab Start"
        )
        p_end_pname = "Prac Loop End" if "Prac Loop End" in params else "Tape Grab End"
        if p_end_pname in params and p_start_pname in params:
            kids.append(
                G.entry(
                    "prac grab amber fill",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "px_clear.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", "prac_hl_amber.png"),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params[p_end_pname]["index"]),
                    ),
                    "%d %d %d %d" % (hl_x, p_by, hl_w, p_bh),
                    "No",
                    "Hide",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "prac grab left mask",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "px_clear.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", "prac_hl_mask.png"),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params[p_start_pname]["index"]),
                    ),
                    "%d %d %d %d" % (hl_x, p_by, hl_w, p_bh),
                    "No",
                    "Hide",
                    "Always",
                )
            )
        wb_y, wb_h = p_by + 2, p_bh - 4
        for bi in range(p_nbars):
            bx = p_sx + bi * (p_bw + p_gap)
            pname_b = "Tape %02d" % (bi + 1)
            if pname_b not in params:
                continue
            pidx_b = params[pname_b]["index"]
            col_t = "fff7d47a" if (bi % 2 == 0) else "ffe8af45"
            col_b = "e6e8af45" if (bi % 2 == 0) else "d8d49a34"
            kids.append(
                G.entry(
                    "prac bar top %02d" % bi,
                    "Slider",
                    G.obj(
                        ("version", 2),
                        ("sliderType", "ColourBar"),
                        ("direction", "Vertical"),
                        ("backgroundColour", "00000000"),
                        ("outlineColour", "00000000"),
                        ("valueColour", col_t),
                        ("isBipolar", True),
                        ("handleName", "Parameter %d" % pidx_b),
                    ),
                    "%d %d %d %d" % (bx, wb_y, p_bw, wb_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "prac bar bot %02d" % bi,
                    "Slider",
                    G.obj(
                        ("version", 2),
                        ("sliderType", "ColourBar"),
                        ("direction", "Vertical"),
                        ("backgroundColour", "00000000"),
                        ("outlineColour", "00000000"),
                        ("valueColour", col_b),
                        ("isBipolar", True),
                        ("handleName", "Invert/Parameter %d" % pidx_b),
                    ),
                    "%d %d %d %d" % (bx, wb_y, p_bw, wb_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
        if "Tape Aud Cursor" in params and "Practice Loop" in params:
            kids.append(
                G.entry(
                    "prac playhead cursor",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_prac_cursor.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        (
                            "handleName",
                            "Parameter %d" % params["Tape Aud Cursor"]["index"],
                        ),
                    ),
                    "%d %d %d %d" % (hl_x - 6, p_by, hl_w + 12, p_bh),
                    "No",
                    "Hide",
                    "Always",
                    invalidating=[
                        "NonZero/Parameter %d" % params["Practice Loop"]["index"]
                    ],
                )
            )
        # Full-height glowing antique-gold frame bars closing the Start & End edges of the amber loop window
        if p_start_pname in params and p_end_pname in params:
            kids.append(
                G.entry(
                    "prac wing L bar",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_prac_wing_l_bar.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params[p_start_pname]["index"]),
                    ),
                    "%d %d %d %d" % (hl_x - 12, p_by, hl_w + 24, p_bh),
                    "No",
                    "Hide",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "prac wing R bar",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_prac_wing_r_bar.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params[p_end_pname]["index"]),
                    ),
                    "%d %d %d %d" % (hl_x - 12, p_by, hl_w + 24, p_bh),
                    "No",
                    "Hide",
                    "Always",
                )
            )
            # Keep the three 54 px editing gestures above the passive graph layers.
            band_h = p_bh // 3
            kids.append(
                G.entry(
                    "prac wing L drag",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_prac_wing_l_hit.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params[p_start_pname]["index"]),
                    ),
                    "%d %d %d %d" % (hl_x - 14, p_by, hl_w + 28, band_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
            if "Prac Loop Pan" in params:
                kids.append(
                    G.entry(
                        "prac window pan drag",
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "marker_prac_pan_grip.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", ""),
                            ("revealType", "Normal"),
                            (
                                "handleName",
                                "Parameter %d" % params["Prac Loop Pan"]["index"],
                            ),
                        ),
                        "%d %d %d %d" % (hl_x - 14, p_by + band_h, hl_w + 28, band_h),
                        "No",
                        "Show",
                        "Always",
                    )
                )
            kids.append(
                G.entry(
                    "prac wing R drag",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_prac_wing_r_hit.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params[p_end_pname]["index"]),
                    ),
                    "%d %d %d %d"
                    % (hl_x - 14, p_by + band_h * 2, hl_w + 28, p_bh - band_h * 2),
                    "No",
                    "Show",
                    "Always",
                )
            )

        # Four independent loop bookmarks, A through D.
        bm_slot_idx = params["Bookmark"]["index"] if "Bookmark" in params else None
        for b in range(4):
            bx = COL_X[b] + 6
            st_name = "BM State %c" % (ord("A") + b)
            if st_name in params:
                kids.append(
                    filmstrip_entry(
                        "bm state %d" % b,
                        "bm_slot_strip.png",
                        "%d 531 240 62" % bx,
                        params[st_name]["index"],
                        3,
                    )
                )
            if bm_slot_idx is not None:
                h_png = "bm_hit_%d.png" % b
                kids.append(
                    G.entry(
                        "bm hit %d" % b,
                        "Button",
                        G.button_data(h_png, h_png, b, 4),
                        "%d 531 240 62" % bx,
                        "No",
                        "Show",
                        "Always",
                        remap=[("Data", "Parameter %d" % bm_slot_idx)],
                    )
                )

        # Right-hand practice transport.
        kids.append(
            fixed_text("lbl loop tr", "PRACTICE LOOP", (928, 45, 282, 24), CHAMPAGNE)
        )
        if "Practice Loop" in params:
            kids.append(
                G.entry(
                    "Practice Loop",
                    "btnPracPlay",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "943 72 252 70",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Practice Loop"]["index"])],
                )
            )
        if "Prac Restart" in params:
            kids.append(
                G.entry(
                    "Prac Restart",
                    "btnPracRst",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "943 150 252 52",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Prac Restart"]["index"])],
                )
            )
        if "Prac -1 Bar" in params:
            kids.append(
                G.entry(
                    "Prac -1 Bar",
                    "btnPracBack",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "943 210 122 52",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Prac -1 Bar"]["index"])],
                )
            )
        if "Prac +1 Bar" in params:
            kids.append(
                G.entry(
                    "Prac +1 Bar",
                    "btnPracFwd",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "1073 210 122 52",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Prac +1 Bar"]["index"])],
                )
            )

    if page.get("speaker_oled"):
        # Left Sapphire OLED (x=59..611, y=133..208; "BLUETOOTH" engraved in backplate above glass!)
        if "BT State" in params:
            kids.append(
                filmstrip_entry(
                    "bt state gem",
                    "bt_state_gem.png",
                    "68 156 28 28",
                    params["BT State"]["index"],
                    4,
                )
            )
        kids.append(
            G.entry(
                "oled bt val",
                "Label",
                label_data(
                    "Value",
                    CYAN,
                    24,
                    "Roboto",
                    "Bold",
                    "left verticallyCentred",
                    handle="Parameter %d" % params["BT Status"]["index"],
                ),
                "106 135 326 38",
                "No",
                "Show",
                "Always",
            )
        )
        if "BT Artist" in params:
            kids.append(
                G.entry(
                    "oled bt artist",
                    "Label",
                    label_data(
                        "Value",
                        "fff2e2bd",
                        22,
                        "Roboto",
                        "Bold",
                        "left verticallyCentred",
                        handle="Parameter %d" % params["BT Artist"]["index"],
                    ),
                    "106 173 314 30",
                    "No",
                    "Show",
                    "Always",
                )
            )
        if "BT Meter L" in params and "BT Meter R" in params:
            # Meter images display telemetry without accepting slider gestures.
            for channel, y in (("L", 137), ("R", 159)):
                kids.append(
                    fixed_text(
                        "lbl mtr " + channel, channel, (434, y, 26, 22), CHAMPAGNE
                    )
                )
                kids.append(
                    filmstrip_entry(
                        "bt meter " + channel,
                        "meter_bt.png",
                        "462 %d 136 10" % (y + 6),
                        params["BT Meter " + channel]["index"],
                        69,
                    )
                )
        if "BT Phone Vol" in params:
            kids.append(
                G.entry(
                    "oled phone vol",
                    "Label",
                    label_data(
                        "Value",
                        CHAMPAGNE,
                        22,
                        "Titillium Web",
                        "SemiBold",
                        "horizontallyCentred verticallyCentred",
                        handle="Parameter %d" % params["BT Phone Vol"]["index"],
                    ),
                    "424 181 174 26",
                    "No",
                    "Show",
                    "Always",
                )
            )

        # History shows actual capacity, including the smaller ARM32 buffer.
        if "Hist Rec Dot" in params:
            kids.append(
                filmstrip_entry(
                    "hist rec dot",
                    "hist_rec_dot.png",
                    "682 150 18 18",
                    params["Hist Rec Dot"]["index"],
                    2,
                )
            )
        kids.append(
            G.entry(
                "oled hist val",
                "Label",
                label_data(
                    "Value",
                    AMBER,
                    26.5,
                    "Titillium Web",
                    "SemiBold",
                    "left verticallyCentred",
                    handle="Parameter %d" % params["History"]["index"],
                ),
                "708 141 278 34",
                "No",
                "Show",
                "Always",
            )
        )
        if "Hist Fill" in params:
            kids.append(
                filmstrip_entry(
                    "hist fill bar",
                    "meter_history.png",
                    "682 184 304 10",
                    params["Hist Fill"]["index"],
                    101,
                )
            )
        if "Pulse Purge" in params:
            kids.append(
                filmstrip_entry(
                    "pulse Purge Buffer",
                    "btn_pulse_purge.png",
                    "1004 143 200 64",
                    params["Pulse Purge"]["index"],
                    2,
                )
            )
        if "Purge Buffer" in params:
            kids.append(
                G.entry(
                    "Purge Buffer",
                    "btnPurge",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "1004 143 200 64",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Purge Buffer"]["index"])],
                )
            )

    if page.get("export_oled"):
        # Stack destination and directory on the left of the output/receipt glass.
        kids.append(fixed_text("drv tag", "TO:", (474, 120, 45, 48)))
        kids.append(fixed_text("pth tag", "DIR:", (474, 170, 45, 48)))
        if "Export To" in params:
            kids.append(
                G.entry(
                    "Export To",
                    "vbExpDrivePill",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "524 120 192 48",
                    "Yes",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Export To"]["index"])],
                )
            )
        if "Export Path" in params:
            add_lcd_step_buttons(kids, params, "Export Path", 524, 170, 192, 48)
            kids.append(
                G.entry(
                    "Export Path",
                    "vbExpPathPill",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "%d 170 %d 48" % (524 + STEP_CAP_W, 192 - 2 * STEP_CAP_W),
                    "Yes",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Export Path"]["index"])],
                )
            )
        no_receipt = [
            "IndexedEnabling/0/2/Parameter %d" % params["Export Cfm Show"]["index"]
        ]
        for name, param, colour, y in (
            ("oled drive", "Export Drive", CHAMPAGNE, 130),
            ("oled exp file", "Export Preview", CYAN, 156),
            ("oled kit info", "Export Kit Info", AMBER, 182),
        ):
            handle = "Parameter %d" % params[param]["index"]
            if param == "Export Drive":
                handle = "WithPrefix[DRIVE: ]/" + handle
            kids.append(
                G.entry(
                    name,
                    "Label",
                    label_data(
                        "Value",
                        colour,
                        22,
                        "Titillium Web",
                        "SemiBold",
                        "left verticallyCentred",
                        handle,
                    ),
                    "743 %d 460 26" % y,
                    "No",
                    "Hide",
                    "Always",
                    invalidating=no_receipt,
                )
            )

    if page.get("export_pad_map"):
        # Left Recessed Pad Well (inner well x=57..404, y=122..586)
        if "Export Bank" in params:
            kids.append(
                G.entry(
                    "Export Bank",
                    "radBank",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "64 128 214 50",
                    "Yes",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Export Bank"]["index"])],
                )
            )
        if "Kit Count" in params:
            kids.append(
                G.entry(
                    "kit count val",
                    "Label",
                    label_data(
                        "Value",
                        AMBER,
                        22,
                        "Titillium Web",
                        "SemiBold",
                        "right verticallyCentred",
                        handle="Parameter %d" % params["Kit Count"]["index"],
                    ),
                    "282 128 116 50",
                    "No",
                    "Show",
                    "Always",
                )
            )

        bpad_idx = (
            params["Export Bank Pad"]["index"] if "Export Bank Pad" in params else None
        )
        for k in range(16):
            vis_row = 3 - (k // 4)
            vis_col = k % 4
            px = 64 + vis_col * 86
            py = 183 + vis_row * 83
            cell_pname = "Pad Cell %02d" % (k + 1)
            if cell_pname in params:
                kids.append(
                    filmstrip_entry(
                        "pad cell %02d" % (k + 1),
                        "pad_cell_strip.png",
                        "%d %d 76 76" % (px, py),
                        params[cell_pname]["index"],
                        4,
                    )
                )
            if bpad_idx is not None:
                hit_png = "pad_hit_%02d.png" % k
                kids.append(
                    G.entry(
                        "pad hit %02d" % (k + 1),
                        "Button",
                        G.button_data(hit_png, hit_png, k, 16),
                        "%d %d 76 76" % (px, py),
                        "No",
                        "Show",
                        "Always",
                        remap=[("Data", "Parameter %d" % bpad_idx)],
                    )
                )

        if "Pulse Undo" in params:
            kids.append(
                filmstrip_entry(
                    "pulse Undo Pad",
                    "btn_pulse_undo.png",
                    "64 514 162 62",
                    params["Pulse Undo"]["index"],
                    2,
                )
            )
        if "Undo Pad" in params:
            kids.append(
                G.entry(
                    "Undo Pad",
                    "btnUndo",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "64 514 162 62",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Undo Pad"]["index"])],
                )
            )
        if "Pulse New Kit" in params:
            kids.append(
                filmstrip_entry(
                    "pulse Start New Kit",
                    "btn_pulse_newkit.png",
                    "236 514 162 62",
                    params["Pulse New Kit"]["index"],
                    2,
                )
            )
        if "Start New Kit" in params:
            kids.append(
                G.entry(
                    "Start New Kit",
                    "btnNewKit",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "236 514 162 62",
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params["Start New Kit"]["index"])],
                )
            )

    if page.get("wave_oled"):
        start_x, bar_y, bar_w, gap, bar_h = page["wave_grid"]
        nbars = page["wave_bars"]
        total_w = nbars * bar_w + (nbars - 1) * gap
        theme = page.get("wave_theme", "gold")
        if theme == "gold":
            col_top_a, col_top_b = "fff7d47a", "ffe8af45"
            col_bot_a, col_bot_b = "e6e8af45", "d8d49a34"
        else:
            # Warm champagne-gold unifying CAPTURE waveform with SLICE & PRACTICE!
            col_top_a, col_top_b = "ffefd28e", "ffe0ba66"
            col_bot_a, col_bot_b = "e6e0ba66", "d8c89e4c"

        marker_mode = page.get("wave_markers")
        if marker_mode == "tape":
            kids.extend(tape_navigation(params, 69, 122))
            if "Tape Win Info" in params:
                kids.append(
                    G.entry(
                        "tape win info",
                        "Label",
                        label_data(
                            "Value",
                            AMBER,
                            22.5,
                            "Titillium Web",
                            "SemiBold",
                            "horizontallyCentred verticallyCentred",
                            handle="Parameter %d" % params["Tape Win Info"]["index"],
                        ),
                        "69 179 346 36",
                        "No",
                        "Show",
                        "Always",
                    )
                )
        elif marker_mode == "sample":
            if "Play Sample" in params:
                kids.append(
                    G.entry(
                        "Play Sample",
                        "btnSmplPlay",
                        G.obj(("version", 1), ("handleName", "Data")),
                        "78 133 228 66",
                        "No",
                        "Hide",
                        "Always",
                        remap=[
                            ("Data", "Parameter %d" % params["Play Sample"]["index"])
                        ],
                    )
                )
            kids.append(
                G.entry(
                    "Pad Level",
                    "vbPadLevel",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "78 203 228 78",
                    "Yes",
                    "Hide",
                    "Always",
                    remap=[
                        ("Data", "Parameter %d" % params["Pad Level"]["index"]),
                        ("Display", display_handle(params["Pad Level"])),
                    ],
                )
            )
            if "Sample Info" in params:
                kids.append(
                    G.entry(
                        "sample info val",
                        "Label",
                        label_data(
                            "Value",
                            AMBER,
                            23.0,
                            "Titillium Web",
                            "SemiBold",
                            "horizontallyCentred verticallyCentred",
                            handle="Parameter %d" % params["Sample Info"]["index"],
                        ),
                        "341 127 861 32",
                        "No",
                        "Show",
                        "Always",
                    )
                )
        else:
            if "Slice Info" in params:
                kids.append(
                    G.entry(
                        "slice info val",
                        "Label",
                        label_data(
                            "Value",
                            CYAN,
                            24.0,
                            "Titillium Web",
                            "SemiBold",
                            "left verticallyCentred",
                            handle="Parameter %d" % params["Slice Info"]["index"],
                        ),
                        "80 127 448 46",
                        "No",
                        "Show",
                        "Always",
                    )
                )
            if "Sample Stem" in params:
                kids.append(fixed_text("stem tag", "STEM FOCUS", (798, 126, 154, 48)))
                add_lcd_step_buttons(kids, params, "Sample Stem", 968, 126, 236, 48)
                kids.append(
                    G.entry(
                        "Sample Stem",
                        "vbStemBadge",
                        G.obj(("version", 1), ("handleName", "Data")),
                        "%d 126 %d 48" % (968 + STEP_CAP_W, 236 - 2 * STEP_CAP_W),
                        "Yes",
                        "Hide",
                        "Always",
                        remap=[
                            ("Data", "Parameter %d" % params["Sample Stem"]["index"])
                        ],
                    )
                )

        if marker_mode == "slice" and "Slice Start" in params and "Slice End" in params:
            sview_idx = (
                params["Slice View"]["index"] if "Slice View" in params else None
            )
            all_inv = (
                ["IndexedEnabling/0/2/Parameter %d" % sview_idx]
                if sview_idx is not None
                else None
            )
            zoom_inv = (
                ["IndexedEnabling/1/2/Parameter %d" % sview_idx]
                if sview_idx is not None
                else None
            )

            kids.append(
                G.entry(
                    "active slice cyan fill",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "px_clear.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", "slice_hl_cyan.png"),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params["Slice End"]["index"]),
                    ),
                    "%d %d %d %d" % (start_x, bar_y, total_w, bar_h),
                    "No",
                    "Hide",
                    "Always",
                    invalidating=all_inv,
                )
            )
            kids.append(
                G.entry(
                    "active slice left mask",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "px_clear.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", "slice_hl_mask.png"),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params["Slice Start"]["index"]),
                    ),
                    "%d %d %d %d" % (start_x, bar_y, total_w, bar_h),
                    "No",
                    "Hide",
                    "Always",
                    invalidating=all_inv,
                )
            )
            for m in range(31):
                cname = "Chop %02d" % (m + 1)
                if cname not in params:
                    continue
                cidx = params[cname]["index"]
                cinv = ["NonZero/Parameter %d" % cidx]
                if all_inv:
                    cinv.extend(all_inv)
                kids.append(
                    G.entry(
                        "chop line %02d" % m,
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "marker_chop.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", ""),
                            ("revealType", "Normal"),
                            ("handleName", "Parameter %d" % cidx),
                        ),
                        "%d %d %d %d" % (start_x - 6, bar_y, total_w + 12, bar_h),
                        "No",
                        "Hide",
                        "Always",
                        invalidating=cinv,
                    )
                )
            if zoom_inv and "Zoom Start" in params and "Zoom End" in params:
                kids.append(
                    G.entry(
                        "zoom slice cyan fill",
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "px_clear.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", "slice_hl_cyan.png"),
                            ("revealType", "Normal"),
                            (
                                "handleName",
                                "Parameter %d" % params["Zoom End"]["index"],
                            ),
                        ),
                        "%d %d %d %d" % (start_x, bar_y, total_w, bar_h),
                        "No",
                        "Hide",
                        "Always",
                        invalidating=zoom_inv,
                    )
                )
                kids.append(
                    G.entry(
                        "zoom slice left mask",
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "px_clear.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", "slice_hl_mask.png"),
                            ("revealType", "Normal"),
                            (
                                "handleName",
                                "Parameter %d" % params["Zoom Start"]["index"],
                            ),
                        ),
                        "%d %d %d %d" % (start_x, bar_y, total_w, bar_h),
                        "No",
                        "Hide",
                        "Always",
                        invalidating=zoom_inv,
                    )
                )
        elif (
            marker_mode == "tape"
            and "Tape Pos" in params
            and "Tape Grab Start" in params
            and "Tape Grab End" in params
        ):
            kids.append(
                G.entry(
                    "tape grab amber fill",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "px_clear.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", "tape_hl_amber.png"),
                        ("revealType", "Normal"),
                        (
                            "handleName",
                            "Parameter %d" % params["Tape Grab End"]["index"],
                        ),
                    ),
                    "%d %d %d %d" % (start_x, bar_y, total_w, bar_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "tape grab left mask",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "px_clear.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", "tape_hl_mask.png"),
                        ("revealType", "Normal"),
                        (
                            "handleName",
                            "Parameter %d" % params["Tape Grab Start"]["index"],
                        ),
                    ),
                    "%d %d %d %d" % (start_x, bar_y, total_w, bar_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "tape grab left hairline",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_tape_start.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        (
                            "handleName",
                            "Parameter %d" % params["Tape Grab Start"]["index"],
                        ),
                    ),
                    "%d %d %d %d" % (start_x - 4, bar_y, total_w + 8, bar_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "tape grab right hairline",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_tape_start.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        (
                            "handleName",
                            "Parameter %d" % params["Tape Grab End"]["index"],
                        ),
                    ),
                    "%d %d %d %d" % (start_x - 4, bar_y, total_w + 8, bar_h),
                    "No",
                    "Show",
                    "Always",
                )
            )

        wb_y, wb_h = bar_y + 2, bar_h - 4
        w_prefix = page.get("wave_prefix", "Wave")
        for b in range(nbars):
            pname = "%s %02d" % (w_prefix, b + 1)
            if pname not in params:
                continue
            bx = start_x + b * (bar_w + gap)
            pidx = params[pname]["index"]
            kids.append(
                G.entry(
                    "wave top %02d" % b,
                    "Slider",
                    G.obj(
                        ("version", 2),
                        ("sliderType", "ColourBar"),
                        ("direction", "Vertical"),
                        ("backgroundColour", "00000000"),
                        ("outlineColour", "00000000"),
                        ("valueColour", col_top_a if (b % 2 == 0) else col_top_b),
                        ("isBipolar", True),
                        ("handleName", "Parameter %d" % pidx),
                    ),
                    "%d %d %d %d" % (bx, wb_y, bar_w, wb_h),
                    "No",
                    "Show",
                    "Always",
                )
            )
            kids.append(
                G.entry(
                    "wave bot %02d" % b,
                    "Slider",
                    G.obj(
                        ("version", 2),
                        ("sliderType", "ColourBar"),
                        ("direction", "Vertical"),
                        ("backgroundColour", "00000000"),
                        ("outlineColour", "00000000"),
                        ("valueColour", col_bot_a if (b % 2 == 0) else col_bot_b),
                        ("isBipolar", True),
                        ("handleName", "Invert/Parameter %d" % pidx),
                    ),
                    "%d %d %d %d" % (bx, wb_y, bar_w, wb_h),
                    "No",
                    "Show",
                    "Always",
                )
            )

        if (
            marker_mode == "sample"
            and "Sample Cursor" in params
            and "Play Sample" in params
        ):
            kids.append(
                G.entry(
                    "sample play cursor",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_smpl_cursor.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        (
                            "handleName",
                            "Parameter %d" % params["Sample Cursor"]["index"],
                        ),
                    ),
                    "%d %d %d %d" % (start_x - 6, bar_y, total_w + 12, bar_h),
                    "No",
                    "Hide",
                    "Always",
                    invalidating=[
                        "NonZero/Parameter %d" % params["Play Sample"]["index"]
                    ],
                )
            )

        if marker_mode == "slice" and "Slice Start" in params and "Slice End" in params:
            sview_idx = (
                params["Slice View"]["index"] if "Slice View" in params else None
            )
            all_inv = (
                ["IndexedEnabling/0/2/Parameter %d" % sview_idx]
                if sview_idx is not None
                else None
            )
            zoom_inv = (
                ["IndexedEnabling/1/2/Parameter %d" % sview_idx]
                if sview_idx is not None
                else None
            )
            mx, mw = start_x - 18, total_w + 36
            kids.append(
                G.entry(
                    "slice end marker",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_end.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params["Slice End"]["index"]),
                    ),
                    "%d %d %d %d" % (mx, bar_y, mw, bar_h),
                    "No",
                    "Hide",
                    "Always",
                    invalidating=all_inv,
                )
            )
            kids.append(
                G.entry(
                    "slice start marker",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_start.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params["Slice Start"]["index"]),
                    ),
                    "%d %d %d %d" % (mx, bar_y, mw, bar_h),
                    "No",
                    "Hide",
                    "Always",
                    invalidating=all_inv,
                )
            )
            if zoom_inv and "Zoom Start" in params and "Zoom End" in params:
                kids.append(
                    G.entry(
                        "zoom end marker",
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "marker_end.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", ""),
                            ("revealType", "Normal"),
                            (
                                "handleName",
                                "Parameter %d" % params["Zoom End"]["index"],
                            ),
                        ),
                        "%d %d %d %d" % (mx, bar_y, mw, bar_h),
                        "No",
                        "Hide",
                        "Always",
                        invalidating=zoom_inv,
                    )
                )
                kids.append(
                    G.entry(
                        "zoom start marker",
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "marker_start.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", ""),
                            ("revealType", "Normal"),
                            (
                                "handleName",
                                "Parameter %d" % params["Zoom Start"]["index"],
                            ),
                        ),
                        "%d %d %d %d" % (mx, bar_y, mw, bar_h),
                        "No",
                        "Hide",
                        "Always",
                        invalidating=zoom_inv,
                    )
                )
            # Match PRACTICE's split gestures. Full-height bracket graphics below
            # these hit areas can overlap on short slices, but the drags cannot.
            for mode, visible in (("Slice", all_inv), ("Zoom", zoom_inv)):
                for band, edge in enumerate(("Start", "End")):
                    key = mode + " " + edge
                    kids.append(
                        G.entry(
                            key + " drag",
                            "Slider",
                            G.obj(
                                ("version", 4),
                                ("sliderType", "TrackAndThumb"),
                                ("direction", "Horizontal"),
                                ("thumbImage", "px_clear.png"),
                                ("thumbTrackVisible", False),
                                ("revealedImage", ""),
                                ("revealType", "Normal"),
                                ("handleName", "Parameter %d" % params[key]["index"]),
                            ),
                            "%d %d %d %d"
                            % (
                                start_x,
                                bar_y + band * (bar_h // 2),
                                total_w,
                                bar_h // 2,
                            ),
                            "No",
                            "Hide",
                            "Always",
                            invalidating=visible,
                        )
                    )
        elif marker_mode == "tape" and "Tape Pos" in params:
            if "Tape Aud Cursor" in params and "Audition" in params:
                kids.append(
                    G.entry(
                        "tape aud cursor",
                        "Slider",
                        G.obj(
                            ("version", 4),
                            ("sliderType", "TrackAndThumb"),
                            ("direction", "Horizontal"),
                            ("thumbImage", "marker_aud_cursor.png"),
                            ("thumbTrackVisible", False),
                            ("revealedImage", ""),
                            ("revealType", "Normal"),
                            (
                                "handleName",
                                "Parameter %d" % params["Tape Aud Cursor"]["index"],
                            ),
                        ),
                        "%d %d %d %d" % (start_x - 6, bar_y, total_w + 12, bar_h),
                        "No",
                        "Hide",
                        "Always",
                        invalidating=[
                            "NonZero/Parameter %d" % params["Audition"]["index"]
                        ],
                    )
                )
            mx, mw = start_x - 9, total_w + 18
            kids.append(
                G.entry(
                    "tape playhead marker",
                    "Slider",
                    G.obj(
                        ("version", 4),
                        ("sliderType", "TrackAndThumb"),
                        ("direction", "Horizontal"),
                        ("thumbImage", "marker_tape.png"),
                        ("thumbTrackVisible", False),
                        ("revealedImage", ""),
                        ("revealType", "Normal"),
                        ("handleName", "Parameter %d" % params["Tape Pos"]["index"]),
                    ),
                    "%d %d %d %d" % (mx, bar_y - 8, mw, bar_h + 10),
                    "No",
                    "Show",
                    "Always",
                )
            )

    for ctrl in page["controls"]:
        row, col, comp_name, pname, legend, sx, sw = unpack_ctrl(ctrl)
        p = params[pname]
        sy = page["rows"][row]
        sh = page.get("row_h", {}).get(row, page["slot_h"])
        handle = "Parameter %d" % p["index"]

        if comp_name in PULSE_HALOS:
            pulse_pname, halo_png, hw, hh, hby = PULSE_HALOS[comp_name]
            if pulse_pname in params:
                hx = sx + (sw - hw) // 2
                kids.append(
                    filmstrip_entry(
                        "pulse " + pname,
                        halo_png,
                        "%d %d %d %d" % (hx, sy + hby, hw, hh),
                        params[pulse_pname]["index"],
                        2,
                    )
                )

        if legend:
            if comp_name in HORIZ_KNOB_COMPS:
                kids.append(
                    fixed_text(
                        "leg " + pname,
                        legend,
                        (sx + 98, sy + 20, sw - 104, 24),
                        just="left verticallyCentred",
                    )
                )
            elif comp_name in HORIZ_SL_KNOB_COMPS:
                kids.append(
                    fixed_text(
                        "leg " + pname,
                        legend,
                        (sx + 94, sy + 16, sw - 94, 24),
                        just="left verticallyCentred",
                    )
                )
            elif comp_name in LCD_SEL_COMPS:
                kids.append(
                    fixed_text("leg " + pname, legend, (sx + 4, sy + 3, sw - 8, 24))
                )
            else:
                leg_y = sy + 3 if comp_name.startswith("rad") else sy - 3
                kids.append(
                    fixed_text("leg " + pname, legend, (sx + 4, leg_y, sw - 8, 23))
                )

        remap_pairs = [("Data", handle)]
        if comp_name.startswith("vbKnob"):
            remap_pairs.append(("Display", display_handle(p)))
        use_comp = comp_name
        rst_pname = KNOB_RESET_MAP.get(pname)
        if rst_pname and rst_pname in params and use_comp not in LCD_SEL_COMPS:
            if use_comp == "vbKnobHoriz":
                use_comp = "vbKnobSense" if pname == "Sense" else "vbKnobHorizRst"
            elif use_comp == "vbKnobSlHoriz":
                use_comp = (
                    "vbKnobSlCompactRst" if sw == SAMPLE_LAST_W else "vbKnobSlHorizRst"
                )
            elif use_comp == "vbKnobSlHorizBi":
                use_comp = "vbKnobSlHorizBiRst"
            remap_pairs.append(("Reset", "Parameter %d" % params[rst_pname]["index"]))

        accepts_hw = (
            "Yes" if comp_name not in ACTION_COMPONENTS and can_map(p) else "No"
        )
        ex, ey, ew, eh = sx, sy, sw, sh
        if use_comp in LCD_SEL_OFFSETS:
            ox, oy, ow, oh = LCD_SEL_OFFSETS[use_comp]
            fx, fy, fw, fh = sx + ox, sy + oy, ow, oh
            add_lcd_step_buttons(kids, params, pname, fx, fy, fw, fh)
            ex, ey, ew, eh = fx + STEP_CAP_W, fy, fw - 2 * STEP_CAP_W, fh
        kids.append(
            G.entry(
                pname,
                use_comp,
                G.obj(("version", 1), ("handleName", "Data")),
                "%d %d %d %d" % (ex, ey, ew, eh),
                accepts_hw,
                "Hide",
                "Always",
                remap=remap_pairs,
            )
        )

    # Non-Q-Link row bypass toggles (touchscreen ON/OFF outside the 4-knob Q-Link range!)
    for _row, tpname, tx, ty, tw, th in page.get("row_toggles", []):
        if tpname in params:
            kids.append(
                G.entry(
                    tpname,
                    "btnRowPwr",
                    G.obj(("version", 1), ("handleName", "Data")),
                    "%d %d %d %d" % (tx, ty, tw, th),
                    "No",
                    "Hide",
                    "Always",
                    remap=[("Data", "Parameter %d" % params[tpname]["index"])],
                )
            )

    # Receipt replaces only the read-only output area. Even if a host caches a
    # hidden button, its hit box cannot cover a knob, selector or pad.
    if page.get("export_oled") and "Export Cfm Show" in params:
        cfm_inv = ["NonZero/Parameter %d" % params["Export Cfm Show"]["index"]]
        kids.append(
            filmstrip_entry(
                "export confirm card",
                "export_confirm_card.png",
                "724 125 490 88",
                params["Export Cfm Show"]["index"],
                2,
            )
        )
        if "Export Cfm What" in params:
            kids.append(
                G.entry(
                    "export confirm what",
                    "Label",
                    label_data(
                        "Value",
                        CYAN,
                        22,
                        "Titillium Web",
                        "SemiBold",
                        "left verticallyCentred",
                        handle="Parameter %d" % params["Export Cfm What"]["index"],
                    ),
                    "737 153 342 26",
                    "No",
                    "Hide",
                    "Always",
                    invalidating=cfm_inv,
                )
            )
        if "Export Cfm Path" in params:
            kids.append(
                G.entry(
                    "export confirm path",
                    "Label",
                    label_data(
                        "Value",
                        AMBER,
                        22,
                        "Titillium Web",
                        "SemiBold",
                        "left verticallyCentred",
                        handle="Parameter %d" % params["Export Cfm Path"]["index"],
                    ),
                    "737 180 342 26",
                    "No",
                    "Hide",
                    "Always",
                    invalidating=cfm_inv,
                )
            )
        kids.append(
            G.entry(
                "export confirm ok",
                "btnCfmOk",
                G.obj(("version", 1), ("handleName", "Data")),
                "1086 138 120 62",
                "No",
                "Hide",
                "Always",
                remap=[("Data", "Parameter %d" % params["Export Cfm Show"]["index"])],
                invalidating=cfm_inv,
            )
        )

    return G.component_definition([], kids, "ff140c08")


def build_tui(params):
    seen = {}
    for pg in PAGES:
        for ctrl in pg["controls"]:
            _r, _c, _w, pname, _l, _sx, _sw = unpack_ctrl(ctrl)
            p = params[pname]
            if p["kind"] in ("bool", "choice"):
                seen[p["index"]] = p
    for extra in (
        "Purge Buffer",
        "Start New Kit",
        "Undo Pad",
        "Tape Zoom",
        "Slice View",
        "Export Bank",
        "Export Bank Pad",
        "Export Folder",
        "Pad Mode",
        "Bookmark",
        "Set BM",
        "Play Sample",
        "Sample Tone On",
        "Sample FX On",
        "Sample Env On",
        "Practice Loop",
        "Prac -1 Bar",
        "Prac Restart",
        "Prac +1 Bar",
        "View Pan Back",
        "View Pan Fwd",
        "Export To",
        "Export Path",
        "Export Cfm Show",
    ):
        if extra in params:
            p = params[extra]
            if p["kind"] in ("bool", "choice"):
                seen[p["index"]] = p
    replacements = [
        G.obj(("key", "Parameter %d" % idx), ("value", p["choices"]))
        for idx, p in sorted(seen.items())
    ]

    tabs = []
    for ti, pg in enumerate(PAGES):
        tabs.append(
            G.obj(
                ("version", 1),
                ("tabName", pg["name"]),
                ("fnKeyIndex", ti),
                ("fnKeySubIndex", 0),
                ("componentDefinition", build_tab(pg, params)),
                ("qlinkBoundsData", qlink_rects(pg, params)),
            )
        )

    return G.obj(
        (
            "pageData",
            G.obj(
                ("version", 1),
                (
                    "componentDefinitions",
                    G.obj(
                        ("version", 2),
                        ("importFiles", []),
                        (
                            "localComponentDefinitions",
                            [
                                G.obj(("key", k), ("value", v))
                                for k, v in build_components()
                            ],
                        ),
                    ),
                ),
                ("replacementStrings", replacements),
                ("info", G.obj(("version", 1), ("type", "CompleteDescription"))),
                ("tabs", tabs),
            ),
        )
    )


def build_qlinks(params, tabs):
    # Resolve controls by the actual TUI tab name. The MPC numbers Q-Link
    # tabs from 1, but the function keys in the TUI start at 0.
    pages = {pg["name"]: pg for pg in PAGES}
    entries = []
    for tab in tabs:
        pg = pages.pop(tab["tabName"])
        assigned = {
            G.slot_qlink(r, c): params[pname]["index"]
            for r, c, _w, pname, _l, _sx, _sw in mapped_controls(pg, params)
        }
        entries.append(
            G.obj(
                ("Tab", tab["fnKeyIndex"] + 1),
                ("SubTab", tab["fnKeySubIndex"] + 1),
                ("Bank Direction", "RowTopDown"),
                ("Q-Links", G.Obj(("Q-Link %d" % q, assigned.get(q, -1)) for q in range(1, 17))),
            )
        )
    if pages:
        raise ValueError("Missing TUI tabs: " + ", ".join(pages))
    prog_layout = [
        ("Master", "Bass", "Mid", "Treble"),
        ("Slice Start", "Slice End", "Slice #", "Grid Shift"),
        ("Tape Pos", "Grab BPM", "Grab Bars", "BPM Mode"),
        ("Slice Pitch", "Slice Level", "Target Pad", "Pad Level"),
    ]
    prog_map = {}
    for r, row_names in enumerate(prog_layout):
        for c, nm in enumerate(row_names):
            if not can_map(params[nm]):
                raise ValueError("Unsafe program Q-Link: " + nm)
            prog_map[G.slot_qlink(r, c)] = params[nm]["index"]
    program = G.Obj(("Q-Link %d" % q, prog_map.get(q, -1)) for q in range(1, 17))
    return G.obj(
        ("version", 4),
        ("info", G.obj(("version", 1), ("type", "CompleteDescription"))),
        ("Screen Mode Q-Links", G.obj(("version", 4), ("map", entries))),
        ("Program Mode Q-Links", program),
    )


def art_geometry(tui):
    """Place the printed scales and LCD glass from the live widget bounds."""
    page = json.loads(tui)["pageData"]
    definitions = {
        item["key"]: item["value"]
        for item in page["componentDefinitions"]["localComponentDefinitions"]
    }
    geometry = {}
    for tab in page["tabs"]:
        layout = {"knobs": [], "selectors": []}
        for item in tab["componentDefinition"]["componentsData"]:
            kind = item["componentData"]["type"]
            if kind not in definitions:
                continue
            sx, sy, _, _ = map(int, item["bounds"]["bounds"].split())
            for child in definitions[kind]["componentsData"]:
                data = child["componentData"]["data"]
                drive = (
                    kind == "vbExpDrivePill"
                    and child["componentData"]["type"] == "Label"
                )
                if "knobType" not in data and not drive:
                    continue
                x, y, w, h = map(int, child["bounds"]["bounds"].split())
                is_val_slider = data.get("knobType") == "ValueSlider"
                key = "selectors" if (drive or is_val_slider) else "knobs"
                if is_val_slider:
                    layout[key].append(
                        [sx + x - STEP_CAP_W, sy + y, w + 2 * STEP_CAP_W, h]
                    )
                else:
                    layout[key].append([sx + x, sy + y, w, h])
        geometry[tab["tabName"]] = layout
    return geometry


def archive_retired_assets(skins_dir, build_dir, referenced):
    # Older generators shipped unused art. Only retire known generated names,
    # keeping the original bytes (including any local edits) outside the skin.
    retired = re.compile(
        r"(?:btn_(?:norm_sm|pracloop|vpan_prac_[lr])_[ab]|btn_printfx_(?:on|off)|"
        r"btn_pulse_norm_sm|marker_prac_(?:start|tape)|pocket_dot|"
        r"rad_(?:cntin|drone|evn|pmode|step|zoom_prac)_[0-3]_(?:on|off))\.png"
    )
    backup = os.path.join(build_dir, "retired-skin-assets")
    for name in os.listdir(skins_dir):
        if name in referenced or not retired.fullmatch(name):
            continue
        src = os.path.join(skins_dir, name)
        dst = os.path.join(backup, name)
        if os.path.islink(src) or not os.path.isfile(src) or os.path.lexists(dst):
            print("Skipping existing or non-file backup:", name, file=sys.stderr)
            continue
        os.makedirs(backup, exist_ok=True)
        os.rename(src, dst)


def main():
    params_path = os.path.join(PROJECT, "build", "params.json")
    with open(params_path, "r", encoding="utf-8") as f:
        pdata = json.load(f)
    all_params = pdata["params"]
    params = {p["name"]: p for p in all_params}
    # host_sim currently reports null IDs. Reject ambiguous names and stale
    # layouts instead of silently wiring to the last occurrence of a name.
    if (
        pdata["uid"] != "VQ6E"
        or len(params) != len(all_params)
        or params.get("Export To", {}).get("choices") != ["External", "Internal"]
        or params.get("Tape Zoom", {}).get("choices") != ["Full", "1M", "15S"]
        or any(i != p["index"] for i, p in enumerate(all_params))
        or any(
            params.get(name, {}).get("index") != index
            for name, index in (
                ("Master", 0),
                ("Export To", 113),
                ("Set BM", 325),
                ("Loop Length", 333),
                ("Export Loop", 367),
                ("Play Sample", 383),
                ("Sample Cursor", 384),
                ("Sample Stem Prev", 385),
                ("Export Path Next", 392),
            )
        )
    ):
        raise ValueError("Expected a current, unambiguous BT Sampler build/params.json")
    if os.path.getmtime(params_path) < os.path.getmtime(
        os.path.join(PROJECT, "src", "BTSampler.cpp")
    ):
        print(
            "Warning: host_sim dump predates BTSampler.cpp. Refresh build/params.json before release.",
            file=sys.stderr,
        )

    skins_dir = os.path.join(PROJECT, "skins")
    os.makedirs(skins_dir, exist_ok=True)
    tui = G.dump_json(build_tui(params)) + "\n"
    tabs = json.loads(tui)["pageData"]["tabs"]
    ql = G.dump_json(build_qlinks(params, tabs)) + "\n"
    swift_script = os.path.join(HERE, "render_vellum_art.swift")
    build_dir = os.path.dirname(params_path)
    # Never empty the skin directory before the renderer has succeeded. Preserve
    # unrelated art and the browser tile, which are not generated by this script.
    with tempfile.TemporaryDirectory(dir=build_dir) as stage:
        subprocess.run(
            [
                "swift",
                "-module-cache-path",
                os.path.join(build_dir, ".swift-cache"),
                swift_script,
                stage,
                ASSETS_DIR,
            ],
            check=True,
            text=True,
            input=json.dumps(art_geometry(tui)),
        )
        referenced = set(re.findall(r'"([^"]+\.png)"', tui))
        rendered = {name for name in os.listdir(stage) if name.endswith(".png")}
        if rendered != referenced:
            raise ValueError(
                "Skin and renderer disagree: %s" % sorted(rendered ^ referenced)
            )
        for name, data in (("TUI.json", tui), ("Q-Links.json", ql)):
            with open(os.path.join(stage, name), "w", encoding="utf-8") as f:
                f.write(data)
        for name in os.listdir(stage):
            shutil.copyfile(os.path.join(stage, name), os.path.join(skins_dir, name))
        archive_retired_assets(skins_dir, build_dir, referenced)

    print("Generated Vellum BlueTape six-tab skin in", skins_dir)


if __name__ == "__main__":
    main()
