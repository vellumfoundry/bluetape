#!/usr/bin/env swift
// Run `swift -module-cache-path build/.swift-cache skin-src/preview.swift` from
// the plugin directory after make_skin.py.
// This is an offline compositor, not an MPC screenshot. Coordinates, layers, colours,
// controls, filmstrip frames and text styles come from the generated skin. Demo
// transport/telemetry and deterministic peaks stand in for a session on hardware.
// Pass --defaults for the host_sim dump or --states for additional QA cases.
import Foundation
import CoreGraphics
import CoreText
import ImageIO
import UniformTypeIdentifiers

typealias Object = [String: Any]
let project = URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
let defaults = CommandLine.arguments.contains("--defaults")
let states = CommandLine.arguments.contains("--states")
precondition(!(defaults && states), "Choose --defaults or --states, not both")
let destination = project.appendingPathComponent("build/previews").appendingPathComponent(
    defaults ? "defaults" : states ? "states" : "")
try FileManager.default.createDirectory(at: destination, withIntermediateDirectories: true)

func json(_ path: String) throws -> Object {
    let data = try Data(contentsOf: project.appendingPathComponent(path))
    return try JSONSerialization.jsonObject(with: data) as! Object
}
let page = try json("skins/TUI.json")["pageData"] as! Object
let params = try json("build/params.json")["params"] as! [Object]
let components = page["componentDefinitions"] as! Object
let definitions = Dictionary(uniqueKeysWithValues: (components["localComponentDefinitions"] as! [Object]).map {
    ($0["key"] as! String, $0["value"] as! Object)
})
let replacements = Dictionary(uniqueKeysWithValues: (page["replacementStrings"] as! [Object]).map {
    ($0["key"] as! String, $0["value"] as! [String])
})

// A four-bar, 120 BPM grab with sixteen half-second slices, viewed at slice 6.
// The transport tabs show independent moments, not simultaneous playback.
var demoText = [
    "Header Info": "4B · 120.0 BPM · 16 SLICES",
    "BT Status": "Drift", "BT Artist": "Studio Session", "BT Phone Vol": "PHONE VOL 82%",
    "History": "REC 3:42/10m", "Tape Pos": "-12s", "Tape Win Info": "WIN -12s -> -4s (8.0s)",
    "Slice Info": "SLICE 6 (A06) · 0.50s", "Slice #": "S6 (A06)",
    "Slice Start": "S6 2.50s", "Slice End": "S6 3.00s", "Sample Info": "WHOLE SAMPLE · 8.0s",
    "Export Preview": "Drift_120bpm.xpm", "Export Kit Info": "16 SL -> A01..A16 (FULL)",
    "Kit Count": "8 / 64 PADS", "Export Cfm What": "KIT: Drift_120bpm.xpm (16 PADS)",
    "Export Drive": "STUDIO SSD", "Export Cfm Path": "STUDIO SSD / BT Sampler Exports",
    "Practice Hdr": "102.0 BPM (120.0) · 85%", "Loop Length": "4 BARS", "Speed": "85%"
]
var demo: [String: Double] = [
    "BT State": 1, "BT Meter L": 0.78, "BT Meter R": 0.68, "Hist Fill": 222 / 600, "Hist Rec Dot": 1,
    "Tape Zoom": 1, "Tape Pos": 0.2, "Tape Grab Start": 0.2, "Tape Grab End": 11 / 15,
    "Slice #": 5 / 63, "Slice Start": 5 / 16, "Slice End": 6 / 16,
    "Practice Loop": 1, "Tape Aud Cursor": 0.36, "Prac Loop Start": 0.2, "Prac Loop End": 11 / 15,
    "Prac Loop Pan": 7 / 15, "Speed": 35 / 80, "BM State A": 0.5, "BM State B": 1, "Bookmark": 1 / 3
]
for i in 1...16 {
    demo[String(format: "Pad Cell %02d", i)] = i == 1 ? 1 : (i <= 8 ? 1 / 3 : 0)
    if i < 16 { demo[String(format: "Chop %02d", i)] = Double(i) / 16 }
}
for (prefix, count) in [("Tape", 64), ("Wave", 96)] {
    for i in 0..<count {
        let beat = (count == 96 ? 6 : 8)
        let level = 0.16 + 0.13 * sin(Double(i) * 2.27) + 0.16 * abs(sin(Double(i) * 0.47))
        let peak = level + 0.48 * exp(-Double(i % beat) * 0.72)
        demo[String(format: "%@ %02d", prefix, i + 1)] = 0.5 + min(0.49, peak * 0.5)
    }
}

func parameter(_ handle: String) -> Object {
    guard let index = Int(handle.split(separator: " ").last!), params.indices.contains(index) else {
        fatalError("Unresolved handle \(handle)")
    }
    return params[index]
}
func value(_ handle: String) -> Double {
    let p = parameter(handle)
    let initial = p["default"] as! Double
    let v = defaults ? initial : demo[p["name"] as! String] ?? initial
    return handle.hasPrefix("Invert/") ? 1 - v : v
}
func enabled(_ handle: String) -> Bool {
    let tokens = handle.split(separator: "/")
    if tokens[0] == "NonZero" { return value(handle) != 0 }
    precondition(tokens[0] == "IndexedEnabling", "Unexpected condition \(handle)")
    return Int((value(handle) * (Double(tokens[2])! - 1)).rounded()) == Int(tokens[1])
}
func caption(_ handle: String) -> String {
    if handle.hasPrefix("WithName[") { return String(handle.dropFirst(9).prefix { $0 != "]" }) }
    for modifier in ["WithPrefix[", "WithSuffix["] where handle.hasPrefix(modifier) {
        let pieces = handle.dropFirst(modifier.count).components(separatedBy: "]/")
        let text = caption(pieces[1])
        return modifier == "WithPrefix[" ? pieces[0] + text : text + pieces[0]
    }
    if let choices = replacements[handle] {
        return choices[Int((value(handle) * Double(choices.count - 1)).rounded())]
    }
    let p = parameter(handle)
    if !defaults, let text = demoText[p["name"] as! String] { return text }
    return p["display"] as! String
}
func colour(_ hex: String) -> CGColor {
    let n = UInt32(hex, radix: 16)!
    func byte(_ shift: Int) -> CGFloat { CGFloat((n >> shift) & 255) / 255 }
    return CGColor(srgbRed: byte(16), green: byte(8), blue: byte(0), alpha: byte(24))
}
var assets: [String: CGImage] = [:]
func image(_ name: String) -> CGImage {
    if let cached = assets[name] { return cached }
    let url = project.appendingPathComponent("skins/\(name)")
    guard let src = CGImageSourceCreateWithURL(url as CFURL, nil),
          let result = CGImageSourceCreateImageAtIndex(src, 0, nil) else { fatalError("Missing \(name)") }
    assets[name] = result
    return result
}

// Use local fonts only. Core Text's em size differs from the MPC line height.
let available = Set(CTFontManagerCopyAvailablePostScriptNames() as! [String])
let roboto = available.contains("Roboto-Bold") ? "Roboto-Bold" : "HelveticaNeue-Bold"
let titillium = available.contains("TitilliumWeb-SemiBold") ? "TitilliumWeb-SemiBold" : "HelveticaNeue-Medium"
print("Offline composite, simulated data: \(!defaults). Label fonts: \(roboto), \(titillium)")

func drawLabel(_ ctx: CGContext, _ text: String, _ style: Object, _ rect: CGRect) {
    let spec = style["font"] as! Object
    let face = (spec["name"] as! String) == "Roboto" ? roboto : titillium
    let font = CTFontCreateWithName(face as CFString, (spec["height"] as! Double) * 0.85, nil)
    let attrs: [NSAttributedString.Key: Any] = [
        .init(kCTFontAttributeName as String): font,
        .init(kCTForegroundColorAttributeName as String): colour(style["colour"] as! String)
    ]
    let line = CTLineCreateWithAttributedString(NSAttributedString(string: text, attributes: attrs))
    let width = CTLineGetTypographicBounds(line, nil, nil, nil)
    let just = style["justification"] as! String
    let x = just.contains("left") ? rect.minX : just.contains("right") ? rect.maxX - width : rect.midX - width / 2
    if width > rect.width + 1 { print("Check label width: \(text) (\(Int(width)) > \(Int(rect.width)))") }
    ctx.textPosition = CGPoint(x: x.rounded(), y: (rect.midY - CTFontGetCapHeight(font) / 2).rounded())
    CTLineDraw(line, ctx)
}

// Check visible hit areas and captions per state. Only the top gesture bands
// count as controls on a waveform, not its stacked meter and highlight layers.
var occupied: [(String, CGRect)] = []
func draw(_ ctx: CGContext, _ definition: Object, _ parent: CGRect, _ inherited: [String: String] = [:],
          _ prefix: String = "") {
    for entry in definition["componentsData"] as! [Object] {
        let bounds = entry["bounds"] as! Object
        if bounds["whenVisible"] as? String == "WhenFocussed" { continue }
        if let checks = bounds["additionalInvalidatingHandles"] as? [String], !checks.allSatisfy(enabled) { continue }
        let b = (bounds["bounds"] as! String).split(separator: " ").map { Double($0)! }
        let rect = CGRect(x: parent.minX + b[0], y: parent.maxY - b[1] - b[3], width: b[2], height: b[3])
        let component = entry["componentData"] as! Object
        let type = component["type"] as! String
        let name = prefix + (component["name"] as! String)
        precondition(parent.contains(rect), "\(name) falls outside its parent")
        if ["Label", "Knob", "Button"].contains(type) || name.hasSuffix(" drag") || name == "tape playhead marker" {
            for (other, box) in occupied {
                let overlap = box.intersection(rect)
                precondition(overlap.isEmpty, "\(name) overlaps \(other) by \(overlap)")
            }
            occupied.append((name, rect))
        }
        let data = component["data"] as! Object
        var mapping = inherited
        for item in (entry["handle remapping"] as! Object)["map"] as! [Object] {
            mapping[item["key"] as! String] = item["value"] as? String
        }
        let key = data["handleName"] as? String ?? ""
        let handle = mapping[key] ?? key
        ctx.saveGState()
        defer { ctx.restoreGState() }
        ctx.clip(to: rect)
        if let child = definitions[type] { draw(ctx, child, rect, mapping, name + "/"); continue }
        switch type {
        case "Label",
             "Knob" where data["knobType"] as? String == "ValueSlider":
            drawLabel(ctx, caption(handle), data["textStyle"] as! Object, rect)
        case "Image", "Knob":
            let img = image((data["image"] ?? data["filmStrip"]) as! String)
            let count = data["numFrames"] as? Int ?? 1
            precondition(img.width == Int(rect.width) && img.height == count * Int(rect.height),
                         "Image size mismatch: \(component["name"]!)")
            let frame = count == 1 ? 0 : (value(handle) * Double(count - 1)).rounded()
            let slice = CGRect(x: 0, y: frame * rect.height, width: rect.width, height: rect.height)
            ctx.draw(img.cropping(to: slice)!, in: rect)
        case "Button":
            let steps = max(data["numButtonsInGroup"] as! Int, 2)
            let active = Int((value(handle) * Double(steps - 1)).rounded()) == data["buttonId"] as! Int
            let img = image(data[active ? "onImage" : "offImage"] as! String)
            precondition(img.width == Int(rect.width) && img.height == Int(rect.height), "Wrong button size")
            ctx.draw(img, in: rect)
        case "Slider":
            let v = value(handle)
            if data["sliderType"] as? String == "ColourBar" {
                ctx.setFillColor(colour(data["backgroundColour"] as! String))
                ctx.fill(rect)
                ctx.setFillColor(colour(data["valueColour"] as! String))
                if data["direction"] as? String == "Vertical" {
                    precondition(data["isBipolar"] as! Bool)
                    ctx.fill(CGRect(x: rect.minX, y: rect.midY, width: rect.width, height: (v - 0.5) * rect.height).standardized)
                } else {
                    ctx.fill(CGRect(x: rect.minX, y: rect.minY, width: v * rect.width, height: rect.height))
                }
                ctx.setStrokeColor(colour(data["outlineColour"] as! String))
                ctx.stroke(rect.insetBy(dx: 0.5, dy: 0.5))
            } else {
                precondition(data["sliderType"] as? String == "TrackAndThumb")
                let thumb = image(data["thumbImage"] as! String)
                let name = data["revealedImage"] as! String
                if !name.isEmpty {
                    let reveal = image(name)
                    precondition(reveal.width == Int(rect.width) && reveal.height == Int(rect.height), "Wrong reveal size: \(name)")
                    ctx.saveGState()
                    ctx.clip(to: CGRect(x: rect.minX, y: rect.minY, width: rect.width * v, height: rect.height))
                    ctx.draw(reveal, in: rect)
                    ctx.restoreGState()
                }
                let w = CGFloat(thumb.width), h = CGFloat(thumb.height)
                let x = rect.minX + (rect.width - w) * v
                ctx.draw(thumb, in: CGRect(x: x.rounded(), y: rect.midY - h / 2, width: w, height: h))
            }
        default: fatalError("Unexpected visible component \(type)")
        }
    }
}

func render(_ tab: Object, _ filename: String) {
    occupied.removeAll(keepingCapacity: true)
    let ctx = CGContext(data: nil, width: 1280, height: 628, bitsPerComponent: 8, bytesPerRow: 0,
                        space: CGColorSpace(name: CGColorSpace.sRGB)!,
                        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    draw(ctx, tab["componentDefinition"] as! Object, CGRect(x: 0, y: 0, width: 1280, height: 628))
    let url = destination.appendingPathComponent(filename + ".png")
    let output = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil)!
    CGImageDestinationAddImage(output, ctx.makeImage()!, nil)
    precondition(CGImageDestinationFinalize(output))
    print(url.path)
}
for tab in page["tabs"] as! [Object] {
    let name = (tab["tabName"] as! String).lowercased()
    let original = demo, originalText = demoText
    defer { demo = original; demoText = originalText }
    if states {
        switch name {
        case "speaker":
            demo["BT Active"] = 0
            for key in ["BT State", "BT Meter L", "BT Meter R", "Hist Rec Dot"] { demo[key] = 0 }
            demoText["BT Status"] = "BLUETOOTH OFF"
            demoText["BT Artist"] = "TAP BLUETOOTH TO ENABLE"
            demoText["BT Phone Vol"] = ""
            demoText["History"] = "PAUSED 3:42/10m"
            render(tab, "speaker-off")
        case "capture":
            demo["Audition"] = 1
            render(tab, "capture-audition")
        case "sample":
            demo["Play Sample"] = 1
            demo["Sample Cursor"] = 0.41
            demo["Sample FX On"] = 0
            render(tab, "sample-playing")
        case "slice":
            demo["Slice View"] = 1
            demo["Zoom Start"] = 0.22 / 1.44
            demo["Zoom End"] = 1.22 / 1.44
            render(tab, "slice-zoom")
        case "export":
            demo["Export To"] = 1
            demo["Export Path"] = 1
            demoText["Export Drive"] = "INTERNAL"
            render(tab, "export-internal")
        case "practice":
            demo["Practice Loop"] = 0
            demo["Set BM"] = 1
            demo["Pad Mode"] = 1
            render(tab, "practice-bookmark")
        default: fatalError("Missing QA state: \(name)")
        }
        continue
    }
    render(tab, name)
    if !defaults && name == "export" {
        demo["Export Cfm Show"] = 1
        demoText["Kit Count"] = "16 / 64 PADS"
        for i in 9...16 { demo[String(format: "Pad Cell %02d", i)] = 1 / 3 }
        render(tab, "export-confirm")
    }
}
