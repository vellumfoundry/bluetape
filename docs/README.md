# BlueTape 3.4.0: workflows and architecture

[Installation](../README.md) · [Six-page tour](features.md) · [User workflows](user-workflows.md) · [Architecture](architecture.md)

Vellum's BlueTape has six tabs: **SPEAKER → CAPTURE → SAMPLE → SLICE → EXPORT → PRACTICE**. You can make a kit, save the recording or rehearse a section from the same rolling buffer.

## Which audio do you want to save?

- **A sample or kit:** `GRAB` on **CAPTURE** copies up to 32 seconds. Shape the grab on **SAMPLE**, edit chops on **SLICE**, then choose `GRAB` or `PAD` on **EXPORT**.
- **All recorded history:** `FULL` on **EXPORT** writes one WAV. The buffer holds 4 or 10 minutes depending on the build, with a 2-minute fallback if RAM is tight. Check **SPEAKER** for actual capacity.
- **A practice backing track:** `EXPORT LOOP` on **PRACTICE** prints that page's speed, tuning and focus to a separate WAV. It uses up to 90 seconds of source audio.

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

## User workflows

- [00 · From Bluetooth to a kit or a loop](user-workflows.md#00-end-to-end) ([source](diagrams/00-end-to-end.mmd), [SVG](diagrams/svg/00-end-to-end.svg))
- [01 · Connect a source on SPEAKER](user-workflows.md#01-connect-device) ([source](diagrams/01-connect-device.mmd), [SVG](diagrams/svg/01-connect-device.svg))
- [02 · Read the Bluetooth indicator](user-workflows.md#02-bt-states) ([source](diagrams/02-bt-states.mmd), [SVG](diagrams/svg/02-bt-states.svg))
- [03 · Record and monitor on SPEAKER](user-workflows.md#03-capture-audio) ([source](diagrams/03-capture-audio.mmd), [SVG](diagrams/svg/03-capture-audio.svg))
- [04 · Select on CAPTURE and shape on SAMPLE](user-workflows.md#04-sample-handling) ([source](diagrams/04-sample-handling.mmd), [SVG](diagrams/svg/04-sample-handling.svg))
- [05 · Rehearse and print on PRACTICE](user-workflows.md#05-practice-studio) ([source](diagrams/05-practice-studio.mmd), [SVG](diagrams/svg/05-practice-studio.svg))
- [06 · Choose a slice mode and edit chops](user-workflows.md#06-chop-slice) ([source](diagrams/06-chop-slice.mmd), [SVG](diagrams/svg/06-chop-slice.svg))
- [07 · Choose what EXPORT writes](user-workflows.md#07-export) ([source](diagrams/07-export.mmd), [SVG](diagrams/svg/07-export.svg))
- [08 · Six tabs in screen order](user-workflows.md#08-tab-navigation) ([source](diagrams/08-tab-navigation.mmd), [SVG](diagrams/svg/08-tab-navigation.svg))

## Architecture

- [09 · Stem Focus processing](architecture.md#09-stem-focus) ([source](diagrams/09-stem-focus.mmd), [SVG](diagrams/svg/09-stem-focus.svg))
- [10 · Audio paths and file outputs](architecture.md#10-data-flow-architecture) ([source](diagrams/10-data-flow-architecture.mmd), [SVG](diagrams/svg/10-data-flow-architecture.svg))
- [11 · Thread ownership and project recall](architecture.md#11-realtime-threading) ([source](diagrams/11-realtime-threading.mmd), [SVG](diagrams/svg/11-realtime-threading.svg))

## Maintaining the diagrams

The [Mermaid sources](diagrams/) are canonical. Each numbered section contains the matching source in a `mermaid` fence. Diagram 00 also appears above. The SVG links are for readers without Mermaid support.

After editing a `.mmd` file, copy its contents into each matching fence. To refresh the previews from this directory with Mermaid CLI and a local browser:

```sh
for source in diagrams/*.mmd; do
  name=${source##*/}
  mmdc -i "$source" -o "diagrams/svg/${name%.mmd}.svg" -b transparent --no-font-embed
done
```
