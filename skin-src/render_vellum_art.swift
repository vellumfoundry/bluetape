#!/usr/bin/env swift
// render_vellum_art.swift - Vellum BlueTape hardware skin renderer
//
// Composites Nano Banana's photorealistic 2D empty-bay hardware backplates (nb_bg_*.jpg)
// into exact 1280x628 MPC backplates with precision 21-tick radial knob scales & unified
// recessed radio wells, and renders matching matte-charcoal sculpted keycaps, diffused
// amber/cyan LED bars, brushed-gold hero buttons, and interactive 4x4 MPC pad cells.

import Foundation
import CoreGraphics
import CoreText
import ImageIO
import UniformTypeIdentifiers

let args = CommandLine.arguments
guard args.count >= 3 else {
    fputs("Run make_skin.py to supply the TUI control geometry on stdin.\n", stderr)
    exit(1)
}
let outDir    = args[1]
let assetsDir = args[2]
struct PageLayout: Decodable {
    let knobs: [[CGFloat]]
    let selectors: [[CGFloat]]
}
let layouts = try JSONDecoder().decode([String: PageLayout].self, from: FileHandle.standardInput.readDataToEndOfFile())

enum ButtonTier {
    case heroGold      // Tier 1: Burnished brushed antique-gold cap (GRAB, EXPORT TO MPC)
    case heroTransport // Tier 1: Brushed-gold double-bezel dark hero (PLAY / PAUSE)
    case commitBronze  // Tier 2: Subtle antique-brass rim dark bronze (FLIP, PLAY SLICE)
    case purgeOxblood  // Destructive: Calm deep matte burgundy-oxblood keycap (PURGE, NEW KIT)
    case utility       // Tier 3: Nano Banana matte-charcoal sculpted keycap (calm gunmetal rim, diffused LED)
    case radioSeg      // Segmented radio pill sitting inside a unified recessed console well
}

func makeContext(_ w: Int, _ h: Int) -> CGContext {
    let cs = CGColorSpaceCreateDeviceRGB()
    let ctx = CGContext(
        data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4,
        space: cs, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    )!
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high
    return ctx
}

func savePNG(_ ctx: CGContext, to path: String) {
    guard let img = ctx.makeImage() else { fatalError("makeImage failed for \(path)") }
    let url = URL(fileURLWithPath: path)
    guard let dest = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil) else {
        fatalError("CGImageDestination failed for \(path)")
    }
    CGImageDestinationAddImage(dest, img, nil)
    if !CGImageDestinationFinalize(dest) { fatalError("Failed to write PNG \(path)") }
}

func loadCGImage(_ path: String) -> CGImage {
    guard let src = CGImageSourceCreateWithURL(URL(fileURLWithPath: path) as CFURL, nil),
          let img = CGImageSourceCreateImageAtIndex(src, 0, nil) else {
        fatalError("Missing required image asset: \(path)")
    }
    return img
}

func rgba(_ r: CGFloat, _ g: CGFloat, _ b: CGFloat, _ a: CGFloat = 1.0) -> CGColor {
    CGColor(srgbRed: r / 255.0, green: g / 255.0, blue: b / 255.0, alpha: a)
}

func drawRoundedRect(_ ctx: CGContext, rect: CGRect, radius: CGFloat) -> CGPath {
    CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil)
}

func cgRect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat, totalH: CGFloat = 628) -> CGRect {
    CGRect(x: x, y: totalH - y - h, width: w, height: h)
}

func drawCenteredText(_ ctx: CGContext, text: String, rect: CGRect, fontName: String, size: CGFloat,
                      color: CGColor, shadowColor: CGColor? = nil, tracking: CGFloat = 0.5) {
    let font = CTFontCreateWithName(fontName as CFString, size, nil)
    var attrs: [NSAttributedString.Key: Any] = [
        NSAttributedString.Key(kCTFontAttributeName as String): font,
        NSAttributedString.Key(kCTForegroundColorAttributeName as String): color,
        NSAttributedString.Key(kCTKernAttributeName as String): tracking
    ]
    let line = CTLineCreateWithAttributedString(NSAttributedString(string: text, attributes: attrs))
    var ascent: CGFloat = 0, descent: CGFloat = 0, leading: CGFloat = 0
    let w = CGFloat(CTLineGetTypographicBounds(line, &ascent, &descent, &leading))
    precondition(w <= rect.width + 1, "Engraving exceeds its bounds: \(text) (\(w) > \(rect.width))")
    let tx = rect.midX - w * 0.5
    let ty = rect.midY - (ascent - descent) * 0.5

    if let sc = shadowColor {
        attrs[NSAttributedString.Key(kCTForegroundColorAttributeName as String)] = sc
        let sLine = CTLineCreateWithAttributedString(NSAttributedString(string: text, attributes: attrs))
        ctx.saveGState()
        ctx.textPosition = CGPoint(x: tx, y: ty - 1.1)
        CTLineDraw(sLine, ctx)
        ctx.restoreGState()
    }
    ctx.saveGState()
    ctx.textPosition = CGPoint(x: tx, y: ty)
    CTLineDraw(line, ctx)
    ctx.restoreGState()
}

// ---------------------------------------------------------------------------
// 1. Composite Nano Banana Backplates (1280x628) + 21-Tick Scales + Radio Wells
// ---------------------------------------------------------------------------
struct KnobTickSpec {
    let cx: CGFloat, cy: CGFloat, rIn: CGFloat, rOut: CGFloat, knobR: CGFloat
}
struct WellSpec {
    let x: CGFloat, y: CGFloat, w: CGFloat, h: CGFloat, radius: CGFloat
}

func drawBlueTapeHeader(_ ctx: CGContext) {
    // The three inks from the cassette label run under the brass plate.
    ctx.saveGState()
    let inks = [rgba(22, 64, 90, 0.94), rgba(40, 105, 140, 0.94), rgba(114, 167, 191, 0.94)]
    for (i, ink) in inks.enumerated() {
        ctx.setFillColor(ink)
        ctx.fill(cgRect(258, CGFloat(38 + 7 * i), 144, 6))
    }
    ctx.setShadow(offset: CGSize(width: 0, height: -2), blur: 4.4, color: rgba(7, 3, 2, 0.85))
    ctx.draw(loadCGImage("\(assetsDir)/vellum_badge.png"), in: cgRect(56, 23, 288, 58))
    ctx.restoreGState()

    // Leave the center status window and the live page caption to the TUI.
    ctx.draw(loadCGImage("\(assetsDir)/bluetape_engraving.png"), in: cgRect(854, 19, 208, 62))
}

func compositeBackplate(_ tab: String, radioWells: [WellSpec] = [],
                        badgePills: [WellSpec] = []) {
    let W = 1280, H = 628
    let ctx = makeContext(W, H)
    let layout = layouts[tab]!
    let surface = tab == "SAMPLE" ? "slice" : tab.lowercased()
    let nbFile = "nb_bg_\(surface).jpg"
    let outPath = "\(outDir)/bg_\(tab.lowercased()).png"
    let bgImg = loadCGImage("\(assetsDir)/\(nbFile)")
    ctx.draw(bgImg, in: CGRect(x: 0, y: 0, width: W, height: H))
    if tab != "PRACTICE" {
        drawBlueTapeHeader(ctx)
    }

    // Replace the old, off-centre guide on the original glass. Keep the same
    // neutral base colour as the moving mask on the left of each selection.
    func rule(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat = 1) {
        ctx.setFillColor(rgba(196, 166, 107, 0.28))
        ctx.fill(cgRect(x, y, w, h))
    }
    ctx.setFillColor(rgba(16, 13, 11))
    switch tab {
    case "SPEAKER":
        // The original art assumes a fixed ten-minute buffer. The actual
        // duration varies by device and is shown by the live History field.
        for (centre, text) in [(335, "BLUETOOTH"), (943, "RAM BUFFER")] {
            let plate = cgRect(CGFloat(centre - 110), 106, 220, 24)
            ctx.addPath(drawRoundedRect(ctx, rect: plate, radius: 4))
            ctx.setFillColor(rgba(35, 26, 19))
            ctx.fillPath()
            rule(plate.minX - 70, 118, 62)
            rule(plate.maxX + 8, 118, 62)
            drawCenteredText(ctx, text: text, rect: plate, fontName: "HelveticaNeue-Medium",
                             size: 18, color: rgba(223, 195, 141), shadowColor: rgba(22, 10, 4), tracking: 1.1)
        }
    case "CAPTURE":
        ctx.fill(cgRect(61, 111, 1160, 117))
        rule(431, 119, 1, 102)
        rule(448, 173, 764)
    case "SAMPLE":
        ctx.fill(cgRect(69, 160, 1142, 119))
        rule(323, 135, 1, 140)
        rule(341, 220, 861)
        rule(341, 143, 256)
        rule(946, 143, 256)
    case "SLICE":
        ctx.fill(cgRect(67, 177, 1146, 102))
        rule(67, 228, 1146)
    case "EXPORT":
        rule(729, 132, 1, 74)
    case "PRACTICE":
        ctx.fill(cgRect(82, 105, 776, 162))
        rule(82, 186, 776)
        rule(944, 57, 34)
        rule(1160, 57, 34)

        // Match Slice's recessed seams, centered in the gaps between the four slots.
        // Keep the ends clear of each panel's bevel, including the bookmark row.
        for top: CGFloat in [316, 420, 524] {
            for x: CGFloat in [336, 637, 939] {
                ctx.setFillColor(rgba(8, 3, 2, 0.39))
                ctx.fill(cgRect(x - 1.65, top, 1.65, 74))
                ctx.setFillColor(rgba(255, 239, 208, 0.11))
                ctx.fill(cgRect(x, top, 1.65, 74))
            }
        }
    default: break
    }
    for box in layout.selectors {
        let rect = cgRect(box[0], box[1], box[2], box[3])
        // Leave air around the stacked export fields while keeping a 48 px hit area.
        let inset: CGFloat = tab == "EXPORT" && box[1] < 220 ? 4 : 1.5
        drawLcdSelectorWell(ctx, rect: rect.insetBy(dx: 0, dy: inset), isStepper: true)
    }

    // Subtle recessed badge pills inside OLEDs.
    for pill in badgePills {
        let r = cgRect(pill.x, pill.y, pill.w, pill.h)
        let p = drawRoundedRect(ctx, rect: r, radius: pill.radius)
        ctx.saveGState()
        ctx.addPath(p)
        ctx.setFillColor(rgba(16, 18, 22, 0.72))
        ctx.fillPath()
        ctx.addPath(p)
        ctx.setStrokeColor(rgba(148, 134, 108, 0.36))
        ctx.setLineWidth(1.0)
        ctx.strokePath()
        ctx.restoreGState()
    }

    // Unified recessed console switch wells behind segmented radio groups!
    for well in radioWells {
        let r = cgRect(well.x, well.y, well.w, well.h)
        let p = drawRoundedRect(ctx, rect: r, radius: well.radius)
        ctx.saveGState()
        // Outer subtle catchlight along bottom rim
        ctx.addPath(drawRoundedRect(ctx, rect: r.offsetBy(dx: 0, dy: -1.0), radius: well.radius))
        ctx.setStrokeColor(rgba(235, 206, 150, 0.14))
        ctx.setLineWidth(1.0)
        ctx.strokePath()
        // Recessed obsidian well fill
        ctx.addPath(p)
        ctx.setFillColor(rgba(11, 10, 9, 0.88))
        ctx.fillPath()
        // Crisp inner recessed rim
        ctx.addPath(p)
        ctx.setStrokeColor(rgba(78, 66, 52, 0.55))
        ctx.setLineWidth(1.0)
        ctx.strokePath()
        ctx.restoreGState()
    }

    // Nano Banana 21-tick graduated sunburst scale + soft ambient-occlusion shadow puddle under each knob!
    ctx.saveGState()
    let cs = CGColorSpaceCreateDeviceRGB()
    for box in layout.knobs {
        let radius = box[2] / 2
        let tk = KnobTickSpec(cx: box[0] + radius, cy: box[1] + radius,
                              rIn: radius + 1.5, rOut: radius + 5.5, knobR: radius)
        let cyCG = CGFloat(H) - tk.cy
        // Soft ambient-occlusion shadow puddle beneath the knob skirt
        let shGrad = CGGradient(
            colorsSpace: cs,
            colors: [rgba(0, 0, 0, 0.62), rgba(0, 0, 0, 0.30), rgba(0, 0, 0, 0.0)] as CFArray,
            locations: [0.0, 0.62, 1.0]
        )!
        ctx.drawRadialGradient(
            shGrad,
            startCenter: CGPoint(x: tk.cx + 1.5, y: cyCG - 4.0), startRadius: tk.knobR * 0.45,
            endCenter: CGPoint(x: tk.cx + 1.5, y: cyCG - 4.0), endRadius: tk.knobR * 1.24,
            options: []
        )

        let nTicks = 21
        for t in 0..<nTicks {
            let frac = CGFloat(t) / CGFloat(nTicks - 1)
            let angDeg: CGFloat = 225.0 - frac * 270.0
            let rad = angDeg * .pi / 180.0
            let isEnd = (t == 0 || t == nTicks - 1)
            let isMid = (t == nTicks / 2)
            let isQuarter = (t % 5 == 0)
            let isTopArc = (angDeg >= 62.0 && angDeg <= 118.0)

            let r0 = tk.rIn
            let r1: CGFloat
            if isEnd {
                r1 = tk.rOut + 2.5
            } else if isMid {
                r1 = tk.rOut - 0.3
            } else if isQuarter && !isTopArc {
                r1 = tk.rOut + 1.2
            } else if isTopArc {
                r1 = tk.rOut - 1.2
            } else {
                r1 = tk.rOut - 0.5
            }

            let col: CGColor = (isEnd || isMid)
                ? rgba(240, 214, 148, 0.90)
                : (isQuarter ? rgba(218, 190, 128, 0.68) : rgba(202, 174, 118, 0.42))
            ctx.setStrokeColor(col)
            ctx.setLineWidth((isEnd || isMid) ? 1.55 : (isQuarter ? 1.15 : 0.85))
            ctx.move(to: CGPoint(x: tk.cx + cos(rad) * r0, y: cyCG + sin(rad) * r0))
            ctx.addLine(to: CGPoint(x: tk.cx + cos(rad) * r1, y: cyCG + sin(rad) * r1))
            ctx.strokePath()
        }
    }
    ctx.restoreGState()

    savePNG(ctx, to: outPath)
}

// ---------------------------------------------------------------------------
// 2. Nano Banana Matte-Charcoal Hardware Keycaps, Diffused LEDs & Hero Gold Caps
// ---------------------------------------------------------------------------
func renderButtonPair(baseName: String, label: String, w: Int, h: Int, accent: (CGFloat, CGFloat, CGFloat),
                      isAction: Bool, hasLed: Bool, fontSize: CGFloat,
                      tier: ButtonTier = .utility, padX: CGFloat = 4, padY: CGFloat = 5,
                      hasPulseWindow: Bool = true) {
    let cs = CGColorSpaceCreateDeviceRGB()
    for isOn in [false, true] {
        let lit = (!isAction) && isOn
        let ctx = makeContext(w, h)
        let r = CGRect(x: padX, y: padY, width: CGFloat(w) - padX * 2, height: CGFloat(h) - padY * 2)

        if tier == .radioSeg {
            // Segmented pill inside unified recessed console well (matches Nano Banana BT MONITOR!)
            let segR = r.insetBy(dx: 0.5, dy: 0.5)
            let sp = drawRoundedRect(ctx, rect: segR, radius: 4.5)
            ctx.saveGState()
            ctx.addPath(sp)
            ctx.clip()
            let cols: [CGColor] = lit
                ? [rgba(76, 56, 34), rgba(50, 35, 21), rgba(34, 24, 14)]
                : [rgba(38, 34, 30), rgba(26, 23, 20), rgba(20, 18, 16)]
            let g = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 0.55, 1])!
            ctx.drawLinearGradient(g, start: CGPoint(x: 0, y: segR.maxY), end: CGPoint(x: 0, y: segR.minY), options: [])

            if lit {
                // Soft warm radial bloom spilling down from top LED bar
                let bloom = CGGradient(
                    colorsSpace: cs,
                    colors: [rgba(accent.0, accent.1, accent.2, 0.34), rgba(accent.0, accent.1, accent.2, 0.0)] as CFArray,
                    locations: [0, 1]
                )!
                ctx.drawRadialGradient(
                    bloom,
                    startCenter: CGPoint(x: segR.midX, y: segR.maxY - 5), startRadius: 2,
                    endCenter: CGPoint(x: segR.midX, y: segR.maxY - 5), endRadius: segR.width * 0.55,
                    options: []
                )
                // Crisp luminous top LED light bar (like Nano Banana's AUTO segment!)
                let ledW = min(segR.width * 0.58, 42.0)
                let ledH: CGFloat = segR.height <= 26 ? 2.5 : 3.6
                let ledR = CGRect(x: segR.midX - ledW * 0.5, y: segR.maxY - ledH - (segR.height <= 26 ? 2.0 : 5.0),
                                  width: ledW, height: ledH)
                ctx.addPath(drawRoundedRect(ctx, rect: ledR, radius: ledH * 0.5))
                ctx.setFillColor(rgba(min(255, accent.0 + 45), min(255, accent.1 + 45), min(255, accent.2 + 30), 1.0))
                ctx.fillPath()
            } else {
                // Subtle top micro-bevel
                ctx.setFillColor(rgba(255, 244, 224, 0.05))
                ctx.fill(CGRect(x: segR.minX, y: segR.maxY - 1.2, width: segR.width, height: 1.2))
            }
            ctx.restoreGState()

            // Calm thin rim (warm amber hairline when lit, subtle dark slate when off)
            ctx.saveGState()
            ctx.addPath(sp)
            ctx.setStrokeColor(lit ? rgba(accent.0, accent.1, accent.2, 0.68) : rgba(92, 82, 68, 0.38))
            ctx.setLineWidth(lit ? 1.2 : 0.9)
            ctx.strokePath()
            ctx.restoreGState()

            // Keep all segment captions on one baseline as the LED changes.
            let txtR = CGRect(x: segR.minX + 2, y: segR.minY + 1, width: segR.width - 4, height: segR.height - 7)
            let txtCol = lit ? rgba(255, 244, 214) : rgba(214, 197, 168, 0.95)
            let narrow = w == 78 && (baseName.hasPrefix("rad_mon_") || baseName.hasPrefix("rad_target_"))
            let face = narrow ? "HelveticaNeue-CondensedBold" : "HelveticaNeue-Medium"
            drawCenteredText(ctx, text: label, rect: txtR, fontName: face, size: fontSize,
                             color: txtCol, shadowColor: rgba(0, 0, 0, 0.85), tracking: 0.4)

            let suffix = isOn ? "on" : "off"
            savePNG(ctx, to: "\(outDir)/\(baseName)_\(suffix).png")
            continue
        }

        // --- Recessed outer key-well shadow (gives real machined panel depth!) ---
        ctx.saveGState()
        let wellR = r.insetBy(dx: -2.0, dy: -2.0)
        ctx.addPath(drawRoundedRect(ctx, rect: wellR, radius: 8.0))
        ctx.setFillColor(rgba(6, 5, 4, 0.72))
        ctx.fillPath()
        ctx.addPath(drawRoundedRect(ctx, rect: wellR, radius: 8.0))
        ctx.setStrokeColor(rgba(220, 194, 148, 0.12))
        ctx.setLineWidth(0.9)
        ctx.strokePath()
        ctx.restoreGState()

        // Soft drop shadow under keycap
        ctx.saveGState()
        ctx.setFillColor(rgba(0, 0, 0, 0.65))
        ctx.addPath(drawRoundedRect(ctx, rect: r.offsetBy(dx: 0, dy: -2.0), radius: 6.5))
        ctx.fillPath()
        ctx.restoreGState()

        // Outer bezel (ONLY HeroGold & HeroTransport get bright brushed gold bezels!)
        let bezelPath = drawRoundedRect(ctx, rect: r, radius: 6.5)
        ctx.saveGState()
        ctx.addPath(bezelPath)
        ctx.clip()
        let bCols: [CGColor]
        switch tier {
        case .heroGold:
            bCols = [rgba(246, 224, 156), rgba(206, 166, 80), rgba(126, 92, 34)]
        case .heroTransport:
            bCols = [rgba(232, 204, 134), rgba(182, 146, 76), rgba(116, 88, 38)]
        case .commitBronze:
            bCols = [rgba(148, 124, 82), rgba(92, 74, 46), rgba(52, 40, 24)]
        case .purgeOxblood:
            bCols = [rgba(138, 66, 60), rgba(92, 36, 34), rgba(52, 18, 18)]
        case .utility, .radioSeg:
            bCols = lit
                ? [rgba(116, 98, 72), rgba(66, 56, 44), rgba(38, 32, 26)]
                : [rgba(86, 76, 64), rgba(54, 46, 38), rgba(30, 26, 22)]
        }
        let bGrad = CGGradient(colorsSpace: cs, colors: bCols as CFArray, locations: [0, 0.5, 1])!
        ctx.drawLinearGradient(bGrad, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
        ctx.restoreGState()

        // Inner sculpted tactile keycap
        let inset: CGFloat = (tier == .heroTransport) ? 4.2 : ((tier == .heroGold) ? 2.6 : 1.8)
        let cap = r.insetBy(dx: inset, dy: inset)
        let capPath = drawRoundedRect(ctx, rect: cap, radius: 5.0)
        ctx.saveGState()
        ctx.addPath(capPath)
        ctx.clip()

        let capCols: [CGColor]
        switch tier {
        case .heroGold:
            capCols = [rgba(218, 180, 96), rgba(176, 136, 56), rgba(138, 102, 34)]
        case .heroTransport:
            capCols = [rgba(56, 46, 38), rgba(38, 30, 24), rgba(24, 19, 16)]
        case .commitBronze:
            capCols = [rgba(52, 42, 32), rgba(34, 27, 20), rgba(22, 17, 13)]
        case .purgeOxblood:
            capCols = [rgba(86, 30, 34), rgba(62, 20, 24), rgba(42, 12, 15)]
        case .utility, .radioSeg:
            capCols = [rgba(52, 45, 39), rgba(36, 31, 27), rgba(24, 20, 17)]
        }
        let cGrad = CGGradient(colorsSpace: cs, colors: capCols as CFArray, locations: [0, 0.55, 1])!
        ctx.drawLinearGradient(cGrad, start: CGPoint(x: 0, y: cap.maxY), end: CGPoint(x: 0, y: cap.minY), options: [])

        // Subtle satin top catchlight
        let glintA: CGFloat = (tier == .heroGold) ? 0.34 : 0.11
        ctx.setFillColor(rgba(255, 246, 224, glintA))
        ctx.fill(CGRect(x: cap.minX, y: cap.maxY - 1.5, width: cap.width, height: 1.5))

        // Diffused warm LED bloom across top of cap when lit!
        if lit && hasLed {
            let bloom = CGGradient(
                colorsSpace: cs,
                colors: [rgba(accent.0, accent.1, accent.2, 0.30), rgba(accent.0, accent.1, accent.2, 0.0)] as CFArray,
                locations: [0, 1]
            )!
            ctx.drawRadialGradient(
                bloom,
                startCenter: CGPoint(x: cap.midX, y: cap.maxY - 10), startRadius: 3,
                endCenter: CGPoint(x: cap.midX, y: cap.maxY - 10), endRadius: cap.width * 0.42,
                options: []
            )
        }

        // Top LED indicator slit:
        // - True toggles (hasLed): baked diffused warm LED bar when lit, recessed subtle slot when off
        // - 1-tap momentary actions (isAction): clean transparent LED slit so behind-button FilmStrip flashes on tap!
        let hasActionWindow = isAction && hasPulseWindow && tier != .purgeOxblood && tier != .heroGold && tier != .heroTransport
        if hasLed || hasActionWindow {
            let lw = min(cap.width * 0.32, 68.0)
            let ledH: CGFloat = h <= 70 ? 3.8 : 4.6
            let ledOffset: CGFloat = h <= 70 ? 8.0 : 12.0
            let ledR = CGRect(x: cap.midX - lw * 0.5, y: cap.maxY - ledOffset, width: lw, height: ledH)
            let lp = drawRoundedRect(ctx, rect: ledR, radius: ledH * 0.5)
            if hasActionWindow {
                ctx.saveGState()
                ctx.setBlendMode(.clear)
                ctx.addPath(lp)
                ctx.fillPath()
                ctx.restoreGState()
                ctx.addPath(lp)
                ctx.setStrokeColor(rgba(96, 84, 66, 0.45))
                ctx.setLineWidth(0.8)
                ctx.strokePath()
            } else if lit {
                ctx.setFillColor(rgba(accent.0, accent.1, accent.2, 0.48))
                ctx.fill(ledR.insetBy(dx: -4, dy: -3))
                ctx.addPath(lp)
                ctx.setFillColor(rgba(min(255, accent.0 + 55), min(255, accent.1 + 55), min(255, accent.2 + 45)))
                ctx.fillPath()
            } else {
                ctx.addPath(lp)
                ctx.setFillColor(rgba(14, 12, 10, 0.92))
                ctx.fillPath()
                ctx.addPath(lp)
                ctx.setStrokeColor(rgba(90, 78, 62, 0.35))
                ctx.setLineWidth(0.75)
                ctx.strokePath()
            }
        }
        ctx.restoreGState()

        // Refined Studio Typography
        let ledPad: CGFloat = (hasLed || hasActionWindow) ? (h <= 70 ? 9 : 13) : 0
        let textRect = (hasLed || hasActionWindow)
            ? CGRect(x: cap.minX + 6, y: cap.minY + 2, width: cap.width - 12, height: cap.height - ledPad)
            : cap.insetBy(dx: 6, dy: 2)
        let txtColor: CGColor
        let shColor: CGColor
        let fName: String
        switch tier {
        case .heroGold:
            txtColor = rgba(26, 16, 8, 0.96)
            shColor  = rgba(255, 240, 198, 0.45)
            fName    = "HelveticaNeue-Bold"
        case .heroTransport:
            txtColor = rgba(245, 236, 218, 0.96)
            shColor  = rgba(0, 0, 0, 0.90)
            fName    = "HelveticaNeue-Medium"
        case .commitBronze:
            txtColor = rgba(248, 212, 132, 0.96)
            shColor  = rgba(0, 0, 0, 0.92)
            fName    = "HelveticaNeue-Medium"
        case .purgeOxblood:
            txtColor = rgba(242, 214, 206, 0.95)
            shColor  = rgba(8, 2, 2, 0.92)
            fName    = "HelveticaNeue-Medium"
        default:
            txtColor = (lit || isAction) ? rgba(246, 236, 216, 0.98) : rgba(224, 207, 178, 0.96)
            shColor  = rgba(0, 0, 0, 0.90)
            fName    = "HelveticaNeue-Medium"
        }
        drawCenteredText(ctx, text: label, rect: textRect, fontName: fName, size: max(20, fontSize),
                         color: txtColor, shadowColor: shColor, tracking: 0.6)

        let suffix = isAction ? (isOn ? "b" : "a") : (isOn ? "on" : "off")
        savePNG(ctx, to: "\(outDir)/\(baseName)_\(suffix).png")
    }
}

// 2-Frame Vertical FilmStrip Behind-Button Pulse Halo (Frame 0 = resting unlit; Frame 1 = glowing press flare)
func renderPulseHalo(path: String, w: Int, h: Int, capPadX: CGFloat, capPadY: CGFloat,
                     rgb: (CGFloat, CGFloat, CGFloat), hasLedRecess: Bool = true) {
    let ctx = makeContext(w, h * 2)

    // Frame 0 (TOP half): calm dark unlit LED recess (only if button has transparent LED slit)
    if hasLedRecess {
        let yOff = CGFloat(h)
        let cap = CGRect(x: capPadX + 2.0, y: yOff + capPadY + 2.0,
                         width: CGFloat(w) - (capPadX + 2.0) * 2,
                         height: CGFloat(h) - (capPadY + 2.0) * 2)
        let lw = min(cap.width * 0.34, 72.0)
        let ledH: CGFloat = h <= 70 ? 6.0 : 7.5
        let ledOffset: CGFloat = h <= 70 ? 9.0 : 13.0
        ctx.setFillColor(rgba(14, 12, 10, 0.94))
        ctx.fill(CGRect(x: cap.midX - lw * 0.5, y: cap.maxY - ledOffset, width: lw, height: ledH))
    }

    // Frame 1 (BOTTOM half): refined luminous press flare
    do {
        let capR = CGRect(x: capPadX, y: capPadY, width: CGFloat(w) - capPadX * 2, height: CGFloat(h) - capPadY * 2)
        for (expand, alpha) in [(6.5 as CGFloat, 0.24 as CGFloat), (4.2, 0.48), (2.2, 0.82)] {
            let r = capR.insetBy(dx: -expand, dy: -expand)
            ctx.saveGState()
            ctx.addPath(drawRoundedRect(ctx, rect: r, radius: 7 + expand * 0.5))
            ctx.setFillColor(rgba(rgb.0, rgb.1, rgb.2, alpha))
            ctx.fillPath()
            ctx.restoreGState()
        }
        ctx.saveGState()
        ctx.addPath(drawRoundedRect(ctx, rect: capR.insetBy(dx: 2, dy: 2), radius: 5))
        ctx.setFillColor(rgba(min(255, rgb.0 + 70), min(255, rgb.1 + 70), min(255, rgb.2 + 60), 1.0))
        ctx.fillPath()
        ctx.restoreGState()
    }
    savePNG(ctx, to: path)
}

func renderHeaderToastGlow(path: String, w: Int, h: Int) {
    let ctx = makeContext(w, h * 2)
    let r = CGRect(x: 1, y: 1, width: CGFloat(w - 2), height: CGFloat(h - 2))
    let p = drawRoundedRect(ctx, rect: r, radius: 5)
    ctx.saveGState()
    ctx.addPath(p)
    ctx.clip()
    let cs = CGColorSpaceCreateDeviceRGB()
    let grad = CGGradient(colorsSpace: cs, colors: [rgba(86, 58, 18, 0.92), rgba(44, 28, 10, 0.95)] as CFArray, locations: [0, 1])!
    ctx.drawLinearGradient(grad, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
    ctx.restoreGState()
    ctx.saveGState()
    ctx.addPath(p)
    ctx.setStrokeColor(rgba(255, 206, 94, 0.95))
    ctx.setLineWidth(1.8)
    ctx.strokePath()
    ctx.restoreGState()
    savePNG(ctx, to: path)
}

// ---------------------------------------------------------------------------
// 3. Waveform Markers, Status Gems & Interactive MPC Pad Cells
// ---------------------------------------------------------------------------
func renderActiveSliceBracket(path: String, w: Int, h: Int, rgb: (CGFloat, CGFloat, CGFloat),
                              isStart: Bool, tag: String) {
    let ctx = makeContext(w, h)
    let cx = CGFloat(w) * 0.5
    ctx.setFillColor(rgba(rgb.0, rgb.1, rgb.2, 0.22))
    ctx.fill(CGRect(x: cx - 3.5, y: 1, width: 7.0, height: CGFloat(h - 2)))
    ctx.setFillColor(rgba(rgb.0, rgb.1, rgb.2, 1.0))
    ctx.fill(CGRect(x: cx - 1.4, y: 0, width: 2.8, height: CGFloat(h)))

    let tabW: CGFloat = 17.0, tabH: CGFloat = 23.0
    // Face inward so neither tab crosses the bezel at the ends of the audio.
    let tabX: CGFloat = isStart ? (cx + 0.5) : (cx - tabW - 0.5)
    let tabY = isStart ? CGFloat(h) - tabH - 1.0 : 1.0
    let tr = CGRect(x: tabX, y: tabY, width: tabW, height: tabH)
    ctx.saveGState()
    ctx.addPath(drawRoundedRect(ctx, rect: tr, radius: 3.0))
    ctx.setFillColor(rgba(rgb.0, rgb.1, rgb.2, 0.96))
    ctx.fillPath()
    ctx.restoreGState()
    drawCenteredText(ctx, text: tag, rect: tr, fontName: "HelveticaNeue-Bold", size: 18.0,
                     color: rgba(16, 12, 8, 0.98), shadowColor: nil, tracking: 0)
    let armW: CGFloat = 9.0
    ctx.setFillColor(rgba(rgb.0, rgb.1, rgb.2, 1.0))
    if isStart {
        ctx.fill(CGRect(x: cx - 1.4, y: CGFloat(h) - 2.5, width: armW, height: 2.5))
        ctx.fill(CGRect(x: cx - 1.4, y: 0, width: armW, height: 2.5))
    } else {
        ctx.fill(CGRect(x: cx + 1.4 - armW, y: CGFloat(h) - 2.5, width: armW, height: 2.5))
        ctx.fill(CGRect(x: cx + 1.4 - armW, y: 0, width: armW, height: 2.5))
    }
    savePNG(ctx, to: path)
}

func renderPassiveChopIBeam(path: String, w: Int, h: Int) {
    let ctx = makeContext(w, h)
    let cx = CGFloat(w) * 0.5
    ctx.setFillColor(rgba(230, 218, 196, 0.36))
    ctx.fill(CGRect(x: cx - 0.5, y: 2, width: 1.2, height: CGFloat(h - 4)))
    ctx.setFillColor(rgba(230, 218, 196, 0.62))
    ctx.fill(CGRect(x: cx - 4.0, y: CGFloat(h - 2), width: 8.0, height: 1.8))
    ctx.fill(CGRect(x: cx - 4.0, y: 0.2, width: 8.0, height: 1.8))
    savePNG(ctx, to: path)
}

func renderActiveSliceHighlight(cyanPath: String, maskPath: String, clearPath: String, w: Int, h: Int) {
    let ctx = makeContext(w, h)
    ctx.setFillColor(rgba(68, 224, 242, 0.14))
    ctx.fill(CGRect(x: 0, y: 1.5, width: CGFloat(w), height: CGFloat(h) - 3.0))
    ctx.setFillColor(rgba(68, 224, 242, 0.55))
    ctx.fill(CGRect(x: 0, y: CGFloat(h) - 1.5, width: CGFloat(w), height: 1.5))
    ctx.fill(CGRect(x: 0, y: 0, width: CGFloat(w), height: 1.5))
    savePNG(ctx, to: cyanPath)

    let mCtx = makeContext(w, h)
    mCtx.setFillColor(rgba(16, 13, 11, 1.0))
    mCtx.fill(CGRect(x: 0, y: 0, width: CGFloat(w), height: CGFloat(h)))
    mCtx.setStrokeColor(rgba(64, 52, 34, 0.65))
    mCtx.setLineWidth(1.0)
    mCtx.move(to: CGPoint(x: 0, y: CGFloat(h) * 0.5))
    mCtx.addLine(to: CGPoint(x: CGFloat(w), y: CGFloat(h) * 0.5))
    mCtx.strokePath()
    savePNG(mCtx, to: maskPath)

    savePNG(makeContext(1, 1), to: clearPath)
}

func renderTapeGrabWindow(amberPath: String, maskPath: String, leftEdgePath: String? = nil, w: Int, h: Int) {
    let ctx = makeContext(w, h)
    ctx.setFillColor(rgba(224, 140, 44, 0.17))
    ctx.fill(CGRect(x: 0, y: 2, width: CGFloat(w), height: CGFloat(h - 4)))
    ctx.setFillColor(rgba(238, 166, 68, 0.26))
    ctx.fill(CGRect(x: 0, y: CGFloat(h - 5), width: CGFloat(w), height: 3))
    ctx.fill(CGRect(x: 0, y: 2, width: CGFloat(w), height: 3))
    ctx.setFillColor(rgba(242, 174, 76, 1.0))
    ctx.fill(CGRect(x: 0, y: CGFloat(h - 2), width: CGFloat(w), height: 2))
    ctx.fill(CGRect(x: 0, y: 0, width: CGFloat(w), height: 2))
    savePNG(ctx, to: amberPath)

    let mCtx = makeContext(w, h)
    mCtx.setFillColor(rgba(16, 13, 11, 1.0))
    mCtx.fill(CGRect(x: 0, y: 0, width: CGFloat(w), height: CGFloat(h)))
    mCtx.setStrokeColor(rgba(74, 62, 49, 0.65))
    mCtx.setLineWidth(1.0)
    mCtx.move(to: CGPoint(x: 0, y: CGFloat(h) * 0.5))
    mCtx.addLine(to: CGPoint(x: CGFloat(w), y: CGFloat(h) * 0.5))
    mCtx.strokePath()
    savePNG(mCtx, to: maskPath)

    guard let leftEdgePath = leftEdgePath else { return }
    let lCtx = makeContext(8, h)
    lCtx.setFillColor(rgba(242, 174, 76, 0.78))
    lCtx.fill(CGRect(x: 3.25, y: 0, width: 1.5, height: CGFloat(h)))
    savePNG(lCtx, to: leftEdgePath)
}

func renderTapePlayhead(path: String, w: Int, h: Int) {
    let ctx = makeContext(w, h)
    let cx = CGFloat(w) * 0.5
    let capH: CGFloat = 10.0
    let needleTop = CGFloat(h) - capH
    ctx.setFillColor(rgba(245, 166, 56, 0.24))
    ctx.fill(CGRect(x: cx - 4.5, y: 0, width: 9.0, height: needleTop))
    ctx.setFillColor(rgba(255, 243, 220, 1.0))
    ctx.fill(CGRect(x: cx - 1.0, y: 0, width: 2.0, height: needleTop + 1.0))
    let halfW: CGFloat = 6.0
    ctx.beginPath()
    ctx.move(to: CGPoint(x: cx - halfW, y: CGFloat(h) - 1))
    ctx.addLine(to: CGPoint(x: cx + halfW, y: CGFloat(h) - 1))
    ctx.addLine(to: CGPoint(x: cx + halfW, y: needleTop + 3.5))
    ctx.addLine(to: CGPoint(x: cx, y: needleTop - 1.0))
    ctx.addLine(to: CGPoint(x: cx - halfW, y: needleTop + 3.5))
    ctx.closePath()
    ctx.setFillColor(rgba(255, 243, 220, 1.0))
    ctx.fillPath()
    savePNG(ctx, to: path)
}

func renderAuditionCursor(path: String, w: Int, h: Int) {
    let ctx = makeContext(w, h)
    let cx = CGFloat(w) * 0.5
    ctx.setFillColor(rgba(76, 226, 240, 0.30))
    ctx.fill(CGRect(x: cx - 3.5, y: 0, width: 7.0, height: CGFloat(h)))
    ctx.setFillColor(rgba(165, 248, 255, 0.98))
    ctx.fill(CGRect(x: cx - 1.1, y: 0, width: 2.2, height: CGFloat(h)))
    ctx.setFillColor(rgba(255, 255, 255, 1.0))
    ctx.fillEllipse(in: CGRect(x: cx - 3.0, y: CGFloat(h) - 6.0, width: 6.0, height: 6.0))
    savePNG(ctx, to: path)
}

func renderPracticeLoopWings(barLPath: String, barRPath: String, hitLPath: String, hitRPath: String, panGripPath: String, h: Int) {
    let cs = CGColorSpaceCreateDeviceRGB()
    let bw = 24
    let cx = CGFloat(bw) * 0.5

    // 1) Full-height golden frame edges.
    for (isRight, path) in [(false, barLPath), (true, barRPath)] {
        let ctx = makeContext(bw, h)
        ctx.setFillColor(rgba(248, 186, 76, 0.28))
        ctx.fill(CGRect(x: cx - 3.5, y: 0, width: 7.0, height: CGFloat(h)))
        ctx.setFillColor(rgba(255, 222, 134, 0.98))
        ctx.fill(CGRect(x: cx - 1.1, y: 0, width: 2.2, height: CGFloat(h)))
        let tickX = isRight ? (cx - 7.5) : cx
        ctx.fill(CGRect(x: tickX, y: CGFloat(h) - 2.4, width: 7.5, height: 2.4))
        ctx.fill(CGRect(x: tickX, y: 0.0, width: 7.5, height: 2.4))
        savePNG(ctx, to: path)
    }

    // 2) Sculpted wing grips for the upper and lower thirds of the loop.
    let hw = 28
    let hh = h / 3
    let hcx = CGFloat(hw) * 0.5
    for (isRight, path) in [(false, hitLPath), (true, hitRPath)] {
        let ctx = makeContext(hw, hh)
        let wingW: CGFloat = 12.0
        let wingH: CGFloat = min(32.0, CGFloat(hh) - 8.0)
        let wy: CGFloat = (CGFloat(hh) - wingH) * 0.5
        let wx: CGFloat = isRight ? (hcx - 1.0) : (hcx - wingW + 1.0)
        let wr = CGRect(x: wx, y: wy, width: wingW, height: wingH)

        ctx.saveGState()
        ctx.addPath(drawRoundedRect(ctx, rect: wr.insetBy(dx: -2.0, dy: -2.0), radius: 5.0))
        ctx.setFillColor(rgba(255, 198, 86, 0.36))
        ctx.fillPath()
        ctx.restoreGState()

        let wp = drawRoundedRect(ctx, rect: wr, radius: 3.8)
        ctx.saveGState()
        ctx.addPath(wp)
        ctx.clip()
        let g = CGGradient(colorsSpace: cs, colors: [rgba(255, 236, 172), rgba(226, 178, 84), rgba(164, 118, 42)] as CFArray, locations: [0, 0.52, 1])!
        ctx.drawLinearGradient(g, start: CGPoint(x: wr.minX, y: wr.maxY), end: CGPoint(x: wr.maxX, y: wr.minY), options: [])
        ctx.restoreGState()

        ctx.saveGState()
        ctx.addPath(wp)
        ctx.setStrokeColor(rgba(255, 244, 206, 0.94))
        ctx.setLineWidth(1.0)
        ctx.strokePath()
        ctx.setFillColor(rgba(48, 30, 12, 0.74))
        ctx.fill(CGRect(x: wr.midX - 0.9, y: wr.minY + 6.0, width: 1.8, height: wr.height - 12.0))
        ctx.restoreGState()

        savePNG(ctx, to: path)
    }

    // 3) Subtle translucent champagne-gold center pan grip pill (shows you can grab the middle to slide the whole window!)
    let pCtx = makeContext(hw, hh)
    let pillW: CGFloat = 22.0, pillH: CGFloat = 20.0
    let pill = CGRect(x: (CGFloat(hw) - pillW) * 0.5, y: (CGFloat(hh) - pillH) * 0.5, width: pillW, height: pillH)
    let pp = drawRoundedRect(pCtx, rect: pill, radius: 4.5)
    pCtx.saveGState()
    pCtx.addPath(pp)
    pCtx.setFillColor(rgba(18, 14, 10, 0.68))
    pCtx.fillPath()
    pCtx.addPath(pp)
    pCtx.setStrokeColor(rgba(246, 212, 134, 0.78))
    pCtx.setLineWidth(1.1)
    pCtx.strokePath()
    pCtx.setFillColor(rgba(255, 232, 168, 0.92))
    for dx: CGFloat in [-4.0, 0.0, 4.0] {
        pCtx.fill(CGRect(x: pill.midX + dx - 0.7, y: pill.minY + 4.5, width: 1.4, height: pill.height - 9.0))
    }
    pCtx.restoreGState()
    savePNG(pCtx, to: panGripPath)
}

func renderBtStateGem(path: String, size: Int) {
    let ctx = makeContext(size, size * 4)
    let cs = CGColorSpaceCreateDeviceRGB()
    let specs: [(CGColor, CGColor, CGColor, CGFloat)] = [
        (rgba(76, 70, 62),    rgba(44, 38, 32),   rgba(22, 18, 15),   0.00),
        (rgba(255, 232, 146), rgba(235, 168, 52), rgba(118, 72, 16),  0.34),
        (rgba(168, 245, 255), rgba(62, 198, 218), rgba(18, 74, 92),   0.38),
        (rgba(230, 252, 255), rgba(76, 226, 240), rgba(18, 128, 156), 0.62),
    ]
    for f in 0..<4 {
        let y0 = CGFloat((3 - f) * size)
        let cx = CGFloat(size) * 0.5, cy = y0 + CGFloat(size) * 0.5
        let (hi, mid, lo, glowA) = specs[f]
        if glowA > 0.01 {
            ctx.setFillColor(rgba(76, 226, 240, glowA * 0.42))
            ctx.fillEllipse(in: CGRect(x: cx - 13, y: cy - 13, width: 26, height: 26))
        }
        ctx.saveGState()
        ctx.addEllipse(in: CGRect(x: cx - 10, y: cy - 10, width: 20, height: 20))
        ctx.clip()
        let bGrad = CGGradient(colorsSpace: cs, colors: [rgba(220, 192, 130), rgba(84, 66, 36)] as CFArray, locations: [0, 1])!
        ctx.drawLinearGradient(bGrad, start: CGPoint(x: cx - 8, y: cy + 8), end: CGPoint(x: cx + 8, y: cy - 8), options: [])
        ctx.restoreGState()
        ctx.saveGState()
        ctx.addEllipse(in: CGRect(x: cx - 7.5, y: cy - 7.5, width: 15, height: 15))
        ctx.clip()
        let jGrad = CGGradient(colorsSpace: cs, colors: [hi, mid, lo] as CFArray, locations: [0.0, 0.48, 1.0])!
        ctx.drawRadialGradient(jGrad, startCenter: CGPoint(x: cx - 2.2, y: cy + 2.2), startRadius: 0.4,
                               endCenter: CGPoint(x: cx, y: cy), endRadius: 8.0, options: .drawsAfterEndLocation)
        ctx.restoreGState()
    }
    savePNG(ctx, to: path)
}

// Read-only horizontal meters. The first frame at the top is always empty.
func renderMeter(path: String, width: Int, steps: Int, well: CGColor, rim: CGColor, fill: CGColor) {
    let ctx = makeContext(width, (steps + 1) * 10)
    for n in 0...steps {
        let box = CGRect(x: 0, y: (steps - n) * 10, width: width, height: 10)
        ctx.setFillColor(well)
        ctx.fill(box)
        ctx.setFillColor(fill)
        ctx.fill(CGRect(x: 0, y: box.minY, width: (box.width * CGFloat(n) / CGFloat(steps)).rounded(), height: 10))
        ctx.setStrokeColor(rim)
        ctx.stroke(box.insetBy(dx: 0.5, dy: 0.5))
    }
    savePNG(ctx, to: path)
}

func renderRecDot(path: String, size: Int) {
    let ctx = makeContext(size, size * 2)
    let cs = CGColorSpaceCreateDeviceRGB()
    for f in 0..<2 {
        let y0 = CGFloat((1 - f) * size)
        let cx = CGFloat(size) * 0.5, cy = y0 + CGFloat(size) * 0.5
        if f == 1 {
            ctx.setFillColor(rgba(255, 72, 52, 0.40))
            ctx.fillEllipse(in: CGRect(x: cx - 8.5, y: cy - 8.5, width: 17, height: 17))
        }
        ctx.saveGState()
        ctx.addEllipse(in: CGRect(x: cx - 5.8, y: cy - 5.8, width: 11.6, height: 11.6))
        ctx.clip()
        let cols: [CGColor] = (f == 1)
            ? [rgba(255, 194, 174), rgba(244, 68, 52), rgba(145, 22, 16)]
            : [rgba(86, 66, 60), rgba(50, 38, 34), rgba(26, 20, 18)]
        let g = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 0.5, 1])!
        ctx.drawRadialGradient(g, startCenter: CGPoint(x: cx - 1.5, y: cy + 1.5), startRadius: 0.3,
                               endCenter: CGPoint(x: cx, y: cy), endRadius: 6.0, options: .drawsAfterEndLocation)
        ctx.restoreGState()
    }
    savePNG(ctx, to: path)
}

// Tactile sculpted MPC pad cells (76x76 per frame, 4 frames)
func renderPadCellStrip(path: String, size: Int) {
    let ctx = makeContext(size, size * 4)
    let cs = CGColorSpaceCreateDeviceRGB()
    for f in 0..<4 {
        let occupied = (f == 1 || f == 3)
        let targeted = (f == 2 || f == 3)
        let y0 = CGFloat((3 - f) * size)
        let outer = CGRect(x: 2, y: y0 + 2, width: CGFloat(size - 4), height: CGFloat(size - 4))
        let cap = outer.insetBy(dx: 2.5, dy: 2.5)

        if targeted {
            ctx.saveGState()
            ctx.addPath(drawRoundedRect(ctx, rect: outer.insetBy(dx: -1.5, dy: -1.5), radius: 7.5))
            ctx.setFillColor(rgba(76, 226, 240, 0.26))
            ctx.fillPath()
            ctx.restoreGState()
        }
        // Subtle recessed pad shadow
        ctx.saveGState()
        ctx.addPath(drawRoundedRect(ctx, rect: cap.offsetBy(dx: 0, dy: -2.0), radius: 5.5))
        ctx.setFillColor(rgba(0, 0, 0, 0.60))
        ctx.fillPath()
        ctx.restoreGState()

        let cp = drawRoundedRect(ctx, rect: cap, radius: 5.5)
        ctx.saveGState()
        ctx.addPath(cp)
        ctx.clip()
        let cols: [CGColor] = occupied
            ? [rgba(224, 186, 98), rgba(182, 138, 56), rgba(126, 90, 30)]
            : [rgba(48, 42, 37), rgba(32, 28, 25), rgba(22, 19, 17)]
        let grad = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 0.55, 1])!
        ctx.drawLinearGradient(grad, start: CGPoint(x: cap.minX, y: cap.maxY), end: CGPoint(x: cap.maxX, y: cap.minY), options: [])
        ctx.setFillColor(rgba(255, 245, 215, occupied ? 0.30 : 0.08))
        ctx.fill(CGRect(x: cap.minX, y: cap.maxY - 1.8, width: cap.width, height: 1.8))
        ctx.restoreGState()

        ctx.saveGState()
        ctx.addPath(cp)
        if targeted {
            ctx.setStrokeColor(rgba(76, 226, 240, 1.0))
            ctx.setLineWidth(2.4)
        } else if occupied {
            ctx.setStrokeColor(rgba(246, 222, 152, 0.85))
            ctx.setLineWidth(1.4)
        } else {
            ctx.setStrokeColor(rgba(104, 92, 74, 0.38))
            ctx.setLineWidth(1.0)
        }
        ctx.strokePath()
        ctx.restoreGState()

        if targeted {
            let bx = cap.maxX - 12, by = cap.maxY - 12
            ctx.setFillColor(rgba(76, 226, 240, 0.36))
            ctx.fillEllipse(in: CGRect(x: bx - 5.5, y: by - 5.5, width: 11, height: 11))
            ctx.setFillColor(rgba(175, 250, 255, 1.0))
            ctx.fillEllipse(in: CGRect(x: bx - 3.2, y: by - 3.2, width: 6.4, height: 6.4))
        }
        if occupied {
            // Top-left smoky corner pill behind pad index ("01".."16") for 10:1 legibility on gold pads
            let numBg = CGRect(x: cap.minX + 4, y: cap.maxY - 27, width: 30, height: 23)
            ctx.saveGState()
            ctx.addPath(drawRoundedRect(ctx, rect: numBg, radius: 3.0))
            ctx.setFillColor(rgba(26, 16, 8, 0.72))
            ctx.fillPath()
            ctx.restoreGState()

            let tagR = CGRect(x: cap.maxX - 35, y: cap.minY + 5, width: 30, height: 23)
            ctx.saveGState()
            ctx.addPath(drawRoundedRect(ctx, rect: tagR, radius: 2.5))
            ctx.setFillColor(rgba(32, 20, 10, 0.72))
            ctx.fillPath()
            ctx.restoreGState()
            drawCenteredText(ctx, text: "IN", rect: tagR, fontName: "HelveticaNeue-Bold", size: 18.0,
                             color: rgba(255, 232, 166, 0.96), shadowColor: nil, tracking: 0.4)
        }
    }
    savePNG(ctx, to: path)
}

func renderPadHitOverlay(path: String, size: Int, idxLabel: String) {
    let ctx = makeContext(size, size)
    let lblR = CGRect(x: 8.5, y: CGFloat(size) - 31.5, width: 30, height: 23)
    drawCenteredText(ctx, text: idxLabel, rect: lblR, fontName: "HelveticaNeue-Medium", size: 18.0,
                     color: rgba(242, 230, 204, 0.92), shadowColor: rgba(0, 0, 0, 0.95), tracking: 0.3)
    savePNG(ctx, to: path)
}

func renderBookmarkStrip(path: String, w: Int, h: Int) {
    let ctx = makeContext(w, h * 3)
    let cs = CGColorSpaceCreateDeviceRGB()
    for f in 0..<3 {
        let y0 = CGFloat((2 - f) * h)
        let r = CGRect(x: 3.0, y: y0 + 3.0, width: CGFloat(w) - 6.0, height: CGFloat(h) - 6.0)
        // Outer recessed well bevel
        let wellP = drawRoundedRect(ctx, rect: r.insetBy(dx: -2.0, dy: -2.0), radius: 9.0)
        ctx.saveGState()
        ctx.addPath(wellP)
        ctx.setFillColor(rgba(14, 10, 8, 0.82))
        ctx.fillPath()
        ctx.restoreGState()

        let p = drawRoundedRect(ctx, rect: r, radius: 7.5)
        ctx.saveGState()
        ctx.addPath(p)
        ctx.clip()
        let cols: [CGColor]
        if f == 2 {
            // Active: illuminated brushed antique gold.
            cols = [rgba(150, 103, 39, 0.96), rgba(92, 60, 19, 0.98)]
        } else if f == 1 {
            // Stored: rich espresso-walnut with warm brass trim
            cols = [rgba(56, 44, 34, 0.96), rgba(30, 24, 19, 0.98)]
        } else {
            // Empty: dim recessed charcoal
            cols = [rgba(38, 32, 28, 0.88), rgba(24, 20, 18, 0.92)]
        }
        let g = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 1])!
        ctx.drawLinearGradient(g, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
        ctx.restoreGState()

        ctx.saveGState()
        ctx.addPath(p)
        if f == 2 {
            ctx.setStrokeColor(rgba(255, 224, 134, 0.96))
            ctx.setLineWidth(1.8)
        } else if f == 1 {
            ctx.setStrokeColor(rgba(218, 178, 102, 0.78))
            ctx.setLineWidth(1.3)
        } else {
            ctx.setStrokeColor(rgba(116, 102, 84, 0.45))
            ctx.setLineWidth(1.1)
        }
        ctx.strokePath()
        ctx.restoreGState()

        // Left horizontal LED indicator pill (bright gold on Active, warm amber on Stored, subtle dim on Empty)
        if f >= 1 {
            let ledR = CGRect(x: r.minX + 14.0, y: r.midY - 3.0, width: 15.0, height: 6.0)
            let ledP = drawRoundedRect(ctx, rect: ledR, radius: 3.0)
            ctx.saveGState()
            if f == 2 {
                ctx.setShadow(offset: .zero, blur: 7.0, color: rgba(255, 236, 152, 0.95))
                ctx.setFillColor(rgba(255, 246, 204, 0.98))
            } else {
                ctx.setShadow(offset: .zero, blur: 6.0, color: rgba(255, 182, 68, 0.88))
                ctx.setFillColor(rgba(255, 198, 92, 0.95))
            }
            ctx.addPath(ledP)
            ctx.fillPath()
            ctx.restoreGState()
        }
    }
    savePNG(ctx, to: path)
}

func renderBookmarkHitLabel(path: String, w: Int, h: Int, tag: String) {
    let ctx = makeContext(w, h)
    let textR = CGRect(x: 0, y: 0, width: CGFloat(w), height: CGFloat(h))
    drawCenteredText(ctx, text: tag, rect: textR, fontName: "HelveticaNeue-Bold", size: 26.0,
                     color: rgba(248, 238, 214, 0.96), shadowColor: rgba(0, 0, 0, 0.92), tracking: 0.7)
    savePNG(ctx, to: path)
}

func renderSamplePlayButtonPair(baseName: String, w: Int, h: Int) {
    let cs = CGColorSpaceCreateDeviceRGB()
    for (suffix, isOn) in [("off", false), ("on", true)] {
        let ctx = makeContext(w, h)
        let r = CGRect(x: 1.5, y: 1.5, width: CGFloat(w) - 3.0, height: CGFloat(h) - 3.0)
        let p = drawRoundedRect(ctx, rect: r, radius: 5.5)
        ctx.saveGState()
        ctx.addPath(p)
        ctx.clip()
        let cols: [CGColor] = isOn
            ? [rgba(226, 178, 76, 0.98), rgba(162, 118, 42, 0.98)]
            : [rgba(46, 39, 32, 0.96), rgba(24, 20, 16, 0.98)]
        let g = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 1])!
        ctx.drawLinearGradient(g, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
        ctx.restoreGState()

        ctx.saveGState()
        ctx.addPath(p)
        ctx.setStrokeColor(isOn ? rgba(255, 232, 148, 0.98) : rgba(196, 162, 102, 0.72))
        ctx.setLineWidth(isOn ? 1.4 : 1.1)
        ctx.strokePath()
        ctx.restoreGState()

        drawCenteredText(ctx, text: isOn ? "■  STOP SAMPLE" : "▶  PLAY SAMPLE",
                         rect: CGRect(x: 4, y: 0, width: CGFloat(w) - 8, height: CGFloat(h)),
                         fontName: "HelveticaNeue-Bold", size: 21.0,
                         color: isOn ? rgba(24, 16, 8, 0.98) : rgba(248, 232, 192, 0.96),
                         shadowColor: isOn ? nil : rgba(0, 0, 0, 0.90), tracking: 0.7)
        savePNG(ctx, to: "\(outDir)/\(baseName)_\(suffix).png")
    }
}

func renderRowBypassButtonPair(baseName: String, w: Int, h: Int) {
    let cs = CGColorSpaceCreateDeviceRGB()
    for (suffix, isOn) in [("off", false), ("on", true)] {
        let ctx = makeContext(w, h)
        let r = CGRect(x: 3.0, y: 3.0, width: CGFloat(w) - 6.0, height: CGFloat(h) - 6.0)
        // Recessed outer well
        let wellP = drawRoundedRect(ctx, rect: r.insetBy(dx: -2.0, dy: -2.0), radius: 8.5)
        ctx.saveGState()
        ctx.addPath(wellP)
        ctx.setFillColor(rgba(12, 9, 7, 0.86))
        ctx.fillPath()
        ctx.restoreGState()

        let p = drawRoundedRect(ctx, rect: r, radius: 7.0)
        ctx.saveGState()
        ctx.addPath(p)
        ctx.clip()
        let cols: [CGColor] = isOn
            ? [rgba(72, 54, 34, 0.98), rgba(36, 26, 16, 0.98)]
            : [rgba(34, 30, 27, 0.94), rgba(20, 17, 15, 0.96)]
        let g = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 1])!
        ctx.drawLinearGradient(g, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
        ctx.restoreGState()

        ctx.saveGState()
        ctx.addPath(p)
        ctx.setStrokeColor(isOn ? rgba(236, 194, 108, 0.92) : rgba(120, 104, 84, 0.48))
        ctx.setLineWidth(isOn ? 1.6 : 1.1)
        ctx.strokePath()
        ctx.restoreGState()

        // Horizontal hardware LED bar near top (CG bottom-up: y = h - 18)
        let ledR = CGRect(x: CGFloat(w) * 0.5 - 14.0, y: CGFloat(h) - 20.0, width: 28.0, height: 6.0)
        let ledP = drawRoundedRect(ctx, rect: ledR, radius: 3.0)
        ctx.saveGState()
        if isOn {
            ctx.setShadow(offset: .zero, blur: 7.5, color: rgba(255, 192, 68, 0.95))
            ctx.setFillColor(rgba(255, 220, 118, 0.98))
        } else {
            ctx.setFillColor(rgba(68, 58, 48, 0.72))
        }
        ctx.addPath(ledP)
        ctx.fillPath()
        ctx.restoreGState()

        drawCenteredText(ctx, text: isOn ? "ON" : "OFF",
                         rect: CGRect(x: 4, y: 11, width: CGFloat(w) - 8, height: 26),
                         fontName: "HelveticaNeue-Bold", size: 18.0,
                         color: isOn ? rgba(252, 240, 208, 0.98) : rgba(209, 195, 172, 0.94),
                         shadowColor: rgba(0, 0, 0, 0.90), tracking: 0.9)
        savePNG(ctx, to: "\(outDir)/\(baseName)_\(suffix).png")
    }
}

func renderExportLoopButtonPair(baseName: String, w: Int, h: Int) {
    let cs = CGColorSpaceCreateDeviceRGB()
    // One-shot: both states must remain visually identical after a tap.
    for suffix in ["a", "b"] {
        let ctx = makeContext(w, h)
        let r = CGRect(x: 3.0, y: 3.0, width: CGFloat(w) - 6.0, height: CGFloat(h) - 6.0)
        let wellP = drawRoundedRect(ctx, rect: r.insetBy(dx: -2.0, dy: -2.0), radius: 9.0)
        ctx.saveGState()
        ctx.addPath(wellP)
        ctx.setFillColor(rgba(14, 10, 8, 0.85))
        ctx.fillPath()
        ctx.restoreGState()

        let p = drawRoundedRect(ctx, rect: r, radius: 7.5)
        ctx.saveGState()
        ctx.addPath(p)
        ctx.clip()
        let cols = [rgba(34, 82, 58, 0.98), rgba(18, 48, 34, 0.98)]
        let g = CGGradient(colorsSpace: cs, colors: cols as CFArray, locations: [0, 1])!
        ctx.drawLinearGradient(g, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
        ctx.restoreGState()

        ctx.saveGState()
        ctx.addPath(p)
        ctx.setStrokeColor(rgba(240, 201, 123, 0.95))
        ctx.setLineWidth(1.8)
        ctx.strokePath()
        ctx.restoreGState()

        drawCenteredText(ctx, text: "EXPORT LOOP  ↗", rect: r,
                         fontName: "HelveticaNeue-Bold", size: 21.0,
                         color: rgba(250, 244, 226, 0.98), shadowColor: rgba(0, 0, 0, 0.90), tracking: 0.8)
        savePNG(ctx, to: "\(outDir)/\(baseName)_\(suffix).png")
    }
}

func drawLcdSelectorWell(_ ctx: CGContext, rect: CGRect, isStepper: Bool) {
    let cs = CGColorSpaceCreateDeviceRGB()
    let r = rect
    // Subtle outer embossed brass trim shadow
    let p = drawRoundedRect(ctx, rect: r, radius: 6.5)
    ctx.saveGState()
    ctx.addPath(drawRoundedRect(ctx, rect: r.insetBy(dx: -1.2, dy: -1.2), radius: 7.5))
    ctx.setFillColor(rgba(0, 0, 0, 0.48))
    ctx.fillPath()
    ctx.restoreGState()

    // Deep recessed smoked obsidian LCD glass body
    ctx.saveGState()
    ctx.addPath(p)
    ctx.clip()
    let glass = CGGradient(colorsSpace: cs, colors: [rgba(11, 16, 20, 0.98), rgba(18, 26, 32, 0.98), rgba(13, 18, 24, 0.98)] as CFArray, locations: [0, 0.55, 1])!
    ctx.drawLinearGradient(glass, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
    // Soft upper glass bevel reflection
    let sheen = CGGradient(colorsSpace: cs, colors: [rgba(255, 255, 255, 0.06), rgba(255, 255, 255, 0.0)] as CFArray, locations: [0, 1])!
    ctx.drawLinearGradient(sheen, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.midY), options: [])
    // Top inner recess shadow
    let sh = CGGradient(colorsSpace: cs, colors: [rgba(0, 0, 0, 0.65), rgba(0, 0, 0, 0.0)] as CFArray, locations: [0, 1])!
    ctx.drawLinearGradient(sh, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.maxY - 7), options: [])

    if isStepper {
        let capW: CGFloat = 36.0
        for isRight in [false, true] {
            let capR = CGRect(x: isRight ? (r.maxX - capW) : r.minX, y: r.minY, width: capW, height: r.height)
            let cg = CGGradient(colorsSpace: cs, colors: [rgba(48, 42, 38, 0.96), rgba(26, 22, 20, 0.98)] as CFArray, locations: [0, 1])!
            ctx.saveGState()
            ctx.clip(to: capR)
            ctx.drawLinearGradient(cg, start: CGPoint(x: 0, y: capR.maxY), end: CGPoint(x: 0, y: capR.minY), options: [])
            ctx.restoreGState()
            // Vertical inner seam divider
            let divX = isRight ? capR.minX : capR.maxX
            ctx.setFillColor(rgba(0, 0, 0, 0.85))
            ctx.fill(CGRect(x: divX - 0.5, y: r.minY, width: 1.2, height: r.height))
            ctx.setFillColor(rgba(186, 162, 114, 0.25))
            ctx.fill(CGRect(x: isRight ? divX + 0.8 : divX - 1.6, y: r.minY + 2, width: 0.8, height: r.height - 4))
            // Crisp geometric CoreGraphics triangle chevron (100% identical L/R, zero font fallback quirks!)
            let cx = capR.midX, cy = capR.midY
            let tw: CGFloat = 4.2, th: CGFloat = 5.0
            ctx.saveGState()
            ctx.beginPath()
            if isRight {
                ctx.move(to: CGPoint(x: cx - tw, y: cy - th))
                ctx.addLine(to: CGPoint(x: cx + tw, y: cy))
                ctx.addLine(to: CGPoint(x: cx - tw, y: cy + th))
            } else {
                ctx.move(to: CGPoint(x: cx + tw, y: cy - th))
                ctx.addLine(to: CGPoint(x: cx - tw, y: cy))
                ctx.addLine(to: CGPoint(x: cx + tw, y: cy + th))
            }
            ctx.closePath()
            ctx.setFillColor(rgba(222, 206, 174, 0.85))
            ctx.fillPath()
            ctx.restoreGState()
        }
    }
    ctx.restoreGState()

    // Crisp antique-brass hairline bevel frame
    ctx.saveGState()
    ctx.addPath(p)
    ctx.setStrokeColor(rgba(176, 148, 98, 0.58))
    ctx.setLineWidth(1.2)
    ctx.strokePath()
    ctx.restoreGState()
}

func renderExportConfirmCard(path: String, w: Int, h: Int) {
    // Frame 0 remains transparent. The active receipt fits inside the status
    // OLED and has no interactive control underneath, even if Hide is ignored.
    let ctx = makeContext(w, h * 2)
    let outer = CGRect(x: 1, y: 1, width: w - 2, height: h - 2)
    let p = drawRoundedRect(ctx, rect: outer, radius: 7)
    ctx.addPath(p)
    ctx.setFillColor(rgba(10, 27, 25))
    ctx.fillPath()
    ctx.addPath(p)
    ctx.setStrokeColor(rgba(228, 193, 117, 0.9))
    ctx.setLineWidth(1.5)
    ctx.strokePath()
    drawCenteredText(ctx, text: "✓  EXPORT COMPLETE", rect: CGRect(x: 10, y: h - 30, width: 222, height: 26),
                     fontName: "HelveticaNeue-Bold", size: 18, color: rgba(246, 218, 146))
    savePNG(ctx, to: path)
}

func scaleFilmstrip(srcPath: String, dstPath: String, targetSize: Int, frames: Int) {
    let img = loadCGImage(srcPath)
    let ctx = makeContext(targetSize, targetSize * frames)
    ctx.draw(img, in: CGRect(x: 0, y: 0, width: targetSize, height: targetSize * frames))
    savePNG(ctx, to: dstPath)
}

// ===========================================================================
// Composite the six panels. Scales and LCDs follow the actual control geometry.
// ===========================================================================
let colX: [CGFloat] = [60, 360, 662, 964]
compositeBackplate("SPEAKER",
    radioWells: [WellSpec(x: colX[2] + 3, y: 403 + 29, w: 246, h: 60, radius: 6.5)],
    badgePills: [WellSpec(x: 424, y: 181, w: 174, h: 26, radius: 4.0)])
compositeBackplate("CAPTURE", radioWells: [
    WellSpec(x: colX[0] + 1, y: 379 + 29, w: 250, h: 60, radius: 6.5), // GRAB BARS
    WellSpec(x: colX[1] + 3, y: 379 + 29, w: 246, h: 60, radius: 6.5), // BPM MODE
    WellSpec(x: colX[0] + 3, y: 502 + 29, w: 246, h: 60, radius: 6.5), // SLICE MODE
    WellSpec(x: colX[1] + 3, y: 502 + 29, w: 246, h: 60, radius: 6.5), // SLICES
])
compositeBackplate("SAMPLE")
compositeBackplate("SLICE", radioWells: [
    WellSpec(x: colX[2] + 3, y: 414 + 27, w: 246, h: 60, radius: 6.5),
    WellSpec(x: colX[3] + 3, y: 414 + 27, w: 246, h: 60, radius: 6.5),
])
compositeBackplate("EXPORT", radioWells: [
    WellSpec(x: 61,  y: 125,      w: 220, h: 56, radius: 5.5), // BANK A|B|C|D
    WellSpec(x: 458, y: 251 + 29, w: 244, h: 60, radius: 6.5), // SOURCE
    WellSpec(x: 720, y: 251 + 29, w: 244, h: 60, radius: 6.5), // PAD AUDIO
    WellSpec(x: 984, y: 251 + 29, w: 244, h: 60, radius: 6.5), // TARGET
    WellSpec(x: 984, y: 376 + 29, w: 244, h: 60, radius: 6.5), // PAD CHOKE
    WellSpec(x: 458, y: 502 + 29, w: 176, h: 60, radius: 6.5), // FOLDER
])
compositeBackplate("PRACTICE")

// 2) Matte-Charcoal Sculpted Keycaps & Hero Brushed-Gold Buttons
let amber: (CGFloat, CGFloat, CGFloat) = (255, 186, 68)
let cyan:  (CGFloat, CGFloat, CGFloat) = (76, 224, 240)
let coral: (CGFloat, CGFloat, CGFloat) = (248, 114, 92)

// SPEAKER Row 1 (slot 252x100) & Row 2 Transport (slot h=80)
renderButtonPair(baseName: "btn_bt",      label: "BLUETOOTH",           w: 240, h: 86, accent: amber, isAction: false, hasLed: true,  fontSize: 19, tier: .utility,       padX: 5, padY: 6)
renderButtonPair(baseName: "btn_pair",    label: "PAIR MODE",           w: 240, h: 86, accent: amber, isAction: false, hasLed: true,  fontSize: 19, tier: .utility,       padX: 5, padY: 6)
renderButtonPair(baseName: "btn_recbuf",  label: "REC BUFFER",          w: 240, h: 86, accent: amber, isAction: false, hasLed: true,  fontSize: 19, tier: .utility,       padX: 5, padY: 6)
renderButtonPair(baseName: "btn_prev",    label: "◀◀  PREV TRACK",      w: 350, h: 74, accent: amber, isAction: true,  hasLed: false, fontSize: 18, tier: .utility,       padX: 6, padY: 5)
renderButtonPair(baseName: "btn_play",    label: "▶ / ❚❚  PLAY / PAUSE", w: 430, h: 78, accent: amber, isAction: true,  hasLed: false, fontSize: 20, tier: .heroTransport, padX: 6, padY: 4)
renderButtonPair(baseName: "btn_next",    label: "NEXT TRACK  ▶▶",      w: 350, h: 74, accent: amber, isAction: true,  hasLed: false, fontSize: 18, tier: .utility,       padX: 6, padY: 5)
renderButtonPair(baseName: "btn_purge",   label: "PURGE",               w: 200, h: 64, accent: coral, isAction: true,  hasLed: false, fontSize: 20, tier: .purgeOxblood,  padX: 4, padY: 4)

// CAPTURE (slot 252x104)
renderButtonPair(baseName: "btn_aud",     label: "LOOP AUDITION",       w: 240, h: 84, accent: amber, isAction: false, hasLed: true,  fontSize: 18, tier: .utility,       padX: 5, padY: 6)
renderButtonPair(baseName: "btn_grab",    label: "GRAB",                w: 240, h: 84, accent: cyan,  isAction: true,  hasLed: false, fontSize: 23, tier: .heroGold,      padX: 5, padY: 6)
renderButtonPair(baseName: "btn_live",    label: "LIVE  ▶|",            w: 240, h: 84, accent: cyan,  isAction: true,  hasLed: false, fontSize: 19, tier: .utility,       padX: 5, padY: 6)
renderButtonPair(baseName: "btn_tap",     label: "TAP TEMPO",           w: 240, h: 84, accent: cyan,  isAction: true,  hasLed: false, fontSize: 19, tier: .utility,       padX: 5, padY: 6)
renderButtonPair(baseName: "btn_flip",    label: "FLIP",                w: 240, h: 84, accent: amber, isAction: true,  hasLed: false, fontSize: 20, tier: .commitBronze,  padX: 5, padY: 6)

// SLICE Row 2 (slot 252x92)
renderButtonPair(baseName: "btn_rev",     label: "REVERSE",             w: 240, h: 78, accent: amber, isAction: false, hasLed: true,  fontSize: 18, tier: .utility,       padX: 5, padY: 5)
renderButtonPair(baseName: "btn_loop",    label: "LOOP",                w: 240, h: 78, accent: amber, isAction: false, hasLed: true,  fontSize: 18, tier: .utility,       padX: 5, padY: 5)
renderButtonPair(baseName: "btn_playsl",  label: "PLAY SLICE  ▶",       w: 240, h: 78, accent: cyan,  isAction: true,  hasLed: false, fontSize: 18, tier: .commitBronze,  padX: 5, padY: 5)
renderButtonPair(baseName: "btn_norm",    label: "NORMALIZE",           w: 240, h: 78, accent: amber, isAction: true,  hasLed: false, fontSize: 18, tier: .utility,       padX: 5, padY: 5)

// EXPORT buttons
renderButtonPair(baseName: "btn_export",  label: "EXPORT TO MPC ↗",     w: 344, h: 86, accent: cyan,  isAction: true,  hasLed: false, fontSize: 21, tier: .heroGold,      padX: 6, padY: 6)
renderButtonPair(baseName: "btn_undo",    label: "UNDO PAD",            w: 162, h: 62, accent: amber, isAction: true,  hasLed: false, fontSize: 20, tier: .utility,       padX: 4, padY: 4)
renderButtonPair(baseName: "btn_newkit",  label: "NEW KIT",             w: 162, h: 62, accent: coral, isAction: true,  hasLed: false, fontSize: 20, tier: .purgeOxblood,  padX: 4, padY: 4)
renderButtonPair(baseName: "btn_prac_play",label: "▶  PLAY / PAUSE",      w: 252, h: 70, accent: cyan,  isAction: false, hasLed: true,  fontSize: 21, tier: .heroGold,      padX: 4, padY: 4)
renderButtonPair(baseName: "btn_prac_back",label: "-1 BAR",               w: 122, h: 52, accent: amber, isAction: true,  hasLed: false, fontSize: 15, tier: .utility,       padX: 3, padY: 3, hasPulseWindow: false)
renderButtonPair(baseName: "btn_prac_rst", label: "RESTART",              w: 252, h: 52, accent: cyan,  isAction: true,  hasLed: false, fontSize: 15, tier: .commitBronze,  padX: 3, padY: 3, hasPulseWindow: false)
renderButtonPair(baseName: "btn_prac_fwd", label: "+1 BAR",               w: 122, h: 52, accent: amber, isAction: true,  hasLed: false, fontSize: 15, tier: .utility,       padX: 3, padY: 3, hasPulseWindow: false)
renderExportLoopButtonPair(baseName: "btn_prac_exp", w: 240, h: 64)
renderRowBypassButtonPair(baseName: "btn_row_pwr", w: 66, h: 66)
renderSamplePlayButtonPair(baseName: "btn_smpl_play", w: 228, h: 66)
renderButtonPair(baseName: "btn_bmset",   label: "SET BOOKMARK",          w: 240, h: 62, accent: amber, isAction: false, hasLed: true,  fontSize: 16, tier: .utility,       padX: 4, padY: 4)
renderButtonPair(baseName: "btn_cfm_ok",  label: "OK",                   w: 120, h: 62, accent: cyan,  isAction: true,  hasLed: false, fontSize: 21, tier: .heroGold,      padX: 4, padY: 4)
savePNG(makeContext(120, 62), to: "\(outDir)/btn_cfm_ok_a.png")
renderExportConfirmCard(path: "\(outDir)/export_confirm_card.png", w: 490, h: 88)

// Behind-Button 2-Frame FilmStrip Pulse Halos & Header Toast Glow (408x41!)
renderPulseHalo(path: "\(outDir)/btn_pulse_cap_cyan.png",  w: 248, h: 84, capPadX: 9, capPadY: 6, rgb: (76, 226, 240),  hasLedRecess: true)
renderPulseHalo(path: "\(outDir)/btn_pulse_cap_gold.png",  w: 248, h: 84, capPadX: 9, capPadY: 6, rgb: (255, 202, 86),  hasLedRecess: true)
renderPulseHalo(path: "\(outDir)/btn_pulse_grab.png",      w: 248, h: 84, capPadX: 9, capPadY: 6, rgb: (76, 226, 240),  hasLedRecess: false)
renderPulseHalo(path: "\(outDir)/btn_pulse_sl_cyan.png",   w: 248, h: 78, capPadX: 9, capPadY: 5, rgb: (76, 226, 240),  hasLedRecess: true)
renderPulseHalo(path: "\(outDir)/btn_pulse_sl_gold.png",   w: 248, h: 78, capPadX: 9, capPadY: 5, rgb: (255, 202, 86),  hasLedRecess: true)
renderPulseHalo(path: "\(outDir)/btn_pulse_export.png",    w: 348, h: 86, capPadX: 8, capPadY: 6, rgb: (76, 226, 240),  hasLedRecess: false)
renderPulseHalo(path: "\(outDir)/btn_pulse_tr_wide.png",   w: 356, h: 74, capPadX: 9, capPadY: 5, rgb: (255, 202, 86),  hasLedRecess: true)
renderPulseHalo(path: "\(outDir)/btn_pulse_tr_hero.png",   w: 436, h: 78, capPadX: 9, capPadY: 4, rgb: (255, 212, 96),  hasLedRecess: false)
renderPulseHalo(path: "\(outDir)/btn_pulse_purge.png",     w: 200, h: 64, capPadX: 4, capPadY: 4, rgb: (255, 114, 86),  hasLedRecess: false)
renderPulseHalo(path: "\(outDir)/btn_pulse_undo.png",      w: 162, h: 62, capPadX: 4, capPadY: 4, rgb: (255, 202, 86),  hasLedRecess: true)
renderPulseHalo(path: "\(outDir)/btn_pulse_newkit.png",    w: 162, h: 62, capPadX: 4, capPadY: 4, rgb: (255, 114, 86),  hasLedRecess: false)
renderHeaderToastGlow(path: "\(outDir)/header_toast_glow.png", w: 408, h: 41)

// 3) Unified Recessed Console Segmented Radios (Nano Banana BT MONITOR style!)
func renderRadioGroup(prefix: String, labels: [String], segW: Int, segH: Int,
                      accent: (CGFloat, CGFloat, CGFloat), fontSize: CGFloat) {
    for (i, lbl) in labels.enumerated() {
        renderButtonPair(baseName: "\(prefix)_\(i)", label: lbl, w: segW, h: segH, accent: accent,
                         isAction: false, hasLed: false, fontSize: fontSize, tier: .radioSeg, padX: 1, padY: 1)
    }
}

renderRadioGroup(prefix: "rad_mon",    labels: ["ALWAYS", "DUCK", "MUTE"],      segW: 78,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_emode",  labels: ["GRAB", "PAD", "FULL"],         segW: 78,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_target", labels: ["NEW KIT", "ADD KIT", "WAV"],   segW: 78,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_padaud", labels: ["FULL GRAB", "TRIMMED"],        segW: 118, segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_choke",  labels: ["MUTE GRP", "POLY"],            segW: 118, segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_folder", labels: ["KIT DIR", "FLAT"],             segW: 84,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_bars",   labels: ["1", "2", "4", "8", "16"],      segW: 48,  segH: 52, accent: amber, fontSize: 20)
renderRadioGroup(prefix: "rad_bpm",    labels: ["AUTO", "PROJ", "MAN"],         segW: 78,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_slmd",   labels: ["GRID", "AUTO", "KEYS"],        segW: 78,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_slc",    labels: ["8", "16", "32", "64"],         segW: 58,  segH: 52, accent: amber, fontSize: 20)
renderRadioGroup(prefix: "rad_play",   labels: ["CHOKE", "POLY", "GATE"],       segW: 78,  segH: 52, accent: amber, fontSize: 18)
renderRadioGroup(prefix: "rad_sview",  labels: ["ALL", "ZOOM"],                 segW: 118, segH: 52, accent: cyan,  fontSize: 18)
renderRadioGroup(prefix: "rad_zoom",   labels: ["FULL", "1M", "15S"],           segW: 72,  segH: 50, accent: amber, fontSize: 18)
// Shared pan controls on CAPTURE and PRACTICE.
do {
    let prefix = "btn_vpan", bw = 56, bh = 50
    let tw: CGFloat = 6.5, th: CGFloat = 8.0
    for (dirTag, isRight) in [("l", false), ("r", true)] {
        for suffix in ["a", "b"] {
            let ctx = makeContext(bw, bh)
            let cs = CGColorSpaceCreateDeviceRGB()
            let r = CGRect(x: 1, y: 1, width: CGFloat(bw - 2), height: CGFloat(bh - 2))
            let p = drawRoundedRect(ctx, rect: r, radius: 5.0)
            ctx.saveGState()
            ctx.addPath(p)
            ctx.clip()
            let g = CGGradient(colorsSpace: cs, colors: [rgba(46, 40, 34, 0.96), rgba(24, 20, 17, 0.98)] as CFArray, locations: [0, 1])!
            ctx.drawLinearGradient(g, start: CGPoint(x: 0, y: r.maxY), end: CGPoint(x: 0, y: r.minY), options: [])
            ctx.restoreGState()
            ctx.saveGState()
            ctx.addPath(p)
            ctx.setStrokeColor(rgba(182, 152, 98, 0.65))
            ctx.setLineWidth(1.15)
            ctx.strokePath()
            let cx = CGFloat(bw) * 0.5, cy = CGFloat(bh) * 0.5
            ctx.beginPath()
            if isRight {
                ctx.move(to: CGPoint(x: cx - tw, y: cy - th))
                ctx.addLine(to: CGPoint(x: cx + tw, y: cy))
                ctx.addLine(to: CGPoint(x: cx - tw, y: cy + th))
            } else {
                ctx.move(to: CGPoint(x: cx + tw, y: cy - th))
                ctx.addLine(to: CGPoint(x: cx - tw, y: cy))
                ctx.addLine(to: CGPoint(x: cx + tw, y: cy + th))
            }
            ctx.closePath()
            ctx.setFillColor(rgba(246, 218, 146, 0.96))
            ctx.fillPath()
            ctx.restoreGState()
            savePNG(ctx, to: "\(outDir)/\(prefix)_\(dirTag)_\(suffix).png")
        }
    }
}
renderRadioGroup(prefix: "rad_bank", labels: ["A", "B", "C", "D"], segW: 52, segH: 50, accent: amber, fontSize: 20)

// Practice Bookmarks (3-frame FilmStrip + 4 wide Row-2 hit overlays) & Expanded 162px Tall Waveform Explorer Assets!
renderBookmarkStrip(path: "\(outDir)/bm_slot_strip.png", w: 240, h: 62)
let bmLabels = ["A", "B", "C", "D"]
for (i, lbl) in bmLabels.enumerated() {
    renderBookmarkHitLabel(path: "\(outDir)/bm_hit_\(i).png", w: 240, h: 62, tag: lbl)
}
renderTapeGrabWindow(
    amberPath:    "\(outDir)/prac_hl_amber.png",
    maskPath:     "\(outDir)/prac_hl_mask.png",
    w: 776, h: 162
)
renderAuditionCursor(path: "\(outDir)/marker_prac_cursor.png", w: 12, h: 162)
renderPracticeLoopWings(
    barLPath:    "\(outDir)/marker_prac_wing_l_bar.png",
    barRPath:    "\(outDir)/marker_prac_wing_r_bar.png",
    hitLPath:    "\(outDir)/marker_prac_wing_l_hit.png",
    hitRPath:    "\(outDir)/marker_prac_wing_r_hit.png",
    panGripPath: "\(outDir)/marker_prac_pan_grip.png",
    h: 162
)

// 4) Status Gems, 76x76 Pad Bank Cells & Waveform Markers/Highlights
renderBtStateGem(path: "\(outDir)/bt_state_gem.png", size: 28)
renderMeter(path: "\(outDir)/meter_bt.png", width: 136, steps: 68,
            well: rgba(20, 22, 26), rim: rgba(74, 59, 38), fill: rgba(255, 194, 82))
renderMeter(path: "\(outDir)/meter_history.png", width: 304, steps: 100,
            well: rgba(28, 17, 16), rim: rgba(88, 58, 40), fill: rgba(232, 168, 60))
renderRecDot(path: "\(outDir)/hist_rec_dot.png", size: 18)
renderPadCellStrip(path: "\(outDir)/pad_cell_strip.png", size: 76)
savePNG(makeContext(48, 48), to: "\(outDir)/btn_step_hit_48.png")
savePNG(makeContext(48, 50), to: "\(outDir)/btn_step_hit_50.png")
savePNG(makeContext(48, 54), to: "\(outDir)/btn_step_hit_54.png")
for k in 0..<16 {
    renderPadHitOverlay(path: String(format: "\(outDir)/pad_hit_%02d.png", k), size: 76, idxLabel: String(format: "%02d", k + 1))
}

renderActiveSliceHighlight(
    cyanPath:  "\(outDir)/slice_hl_cyan.png",
    maskPath:  "\(outDir)/slice_hl_mask.png",
    clearPath: "\(outDir)/px_clear.png",
    w: 1146, h: 100
)
renderPassiveChopIBeam(path: "\(outDir)/marker_chop.png", w: 12, h: 100)
renderActiveSliceBracket(path: "\(outDir)/marker_start.png", w: 36, h: 100, rgb: (76, 226, 240),  isStart: true,  tag: "S")
renderActiveSliceBracket(path: "\(outDir)/marker_end.png",   w: 36, h: 100, rgb: (255, 198, 88),  isStart: false, tag: "E")
renderTapeGrabWindow(
    amberPath:    "\(outDir)/tape_hl_amber.png",
    maskPath:     "\(outDir)/tape_hl_mask.png",
    leftEdgePath: "\(outDir)/marker_tape_start.png",
    w: 764, h: 98
)
renderTapePlayhead(path: "\(outDir)/marker_tape.png", w: 18, h: 108)
renderAuditionCursor(path: "\(outDir)/marker_aud_cursor.png", w: 12, h: 98)
renderAuditionCursor(path: "\(outDir)/marker_smpl_cursor.png", w: 12, h: 112)

// 5) Fluted Ebony & Antique-Brass Rotary Knobs (78px big, 68px med, 64px slice-row)
scaleFilmstrip(srcPath: "\(assetsDir)/knob_amp.png", dstPath: "\(outDir)/knob_vellum_big.png", targetSize: 78, frames: 127)
scaleFilmstrip(srcPath: "\(assetsDir)/knob_amp.png", dstPath: "\(outDir)/knob_vellum_med.png", targetSize: 68, frames: 127)
scaleFilmstrip(srcPath: "\(assetsDir)/knob_amp.png", dstPath: "\(outDir)/knob_vellum_sl.png",  targetSize: 64, frames: 127)

print("Rendered Vellum BlueTape hardware assets.")
