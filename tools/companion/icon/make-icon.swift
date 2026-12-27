// make-icon.swift: draws the application's icon: two switches on the project's dark square, one on, one off.
// SPDX-License-Identifier: MIT
//
//     swift tools/companion/icon/make-icon.swift tools/companion/Resources/AppIcon.icns
//
// Core Graphics only, no window. The square is the one of assets/logo.svg, with the margins of macOS's icons:
// 824 points in a picture of 1024.
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let space = CGColorSpace(name: CGColorSpace.sRGB)!

func colour(_ hexadecimal: Int, _ alpha: CGFloat = 1) -> CGColor {
    let parts = [16, 8, 0].map { CGFloat(hexadecimal >> $0 & 0xff) / 255 }
    return CGColor(colorSpace: space, components: parts + [alpha])!
}

func rounded(_ rectangle: CGRect, _ radius: CGFloat) -> CGPath {
    CGPath(roundedRect: rectangle, cornerWidth: radius, cornerHeight: radius, transform: nil)
}

/// The offset and the blur of a shadow are in pixels, whatever the scale of the drawing.
func setShadow(_ context: CGContext, drop: CGFloat, blur: CGFloat, alpha: CGFloat) {
    let scale = context.ctm.a
    context.setShadow(
        offset: CGSize(width: 0, height: -drop * scale), blur: blur * scale, color: colour(0x000000, alpha)
    )
}

/// A switch: a capsule and its knob, at the right when it is on.
func drawSwitch(_ context: CGContext, at centre: CGPoint, on: Bool) {
    let track = CGRect(x: centre.x - 240, y: centre.y - 130, width: 480, height: 260)
    context.addPath(rounded(track, 130))
    context.setFillColor(on ? colour(0x30d158) : colour(0x3a424d))
    context.fillPath()
    let knob = CGRect(x: on ? track.maxX - 238 : track.minX + 22, y: track.minY + 22, width: 216, height: 216)
    context.saveGState()
    setShadow(context, drop: 6, blur: 14, alpha: 0.35)
    context.setFillColor(on ? colour(0xffffff) : colour(0xaeb6c0))
    context.fillEllipse(in: knob)
    context.restoreGState()
}

/// The picture is drawn in 1024 points whatever its size in pixels. The origin is at the bottom left.
func picture(pixels: Int) -> CGImage {
    let context = CGContext(
        data: nil, width: pixels, height: pixels, bitsPerComponent: 8, bytesPerRow: 0, space: space,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    )!
    let scale = CGFloat(pixels) / 1024
    context.scaleBy(x: scale, y: scale)
    let square = CGRect(x: 100, y: 100, width: 824, height: 824)
    context.saveGState()
    setShadow(context, drop: 10, blur: 24, alpha: 0.3)
    context.addPath(rounded(square, 185))
    context.setFillColor(colour(0x0b0f14))
    context.fillPath()
    context.restoreGState()
    // A thin light edge: the square stays visible on a dark ground.
    context.addPath(rounded(square.insetBy(dx: 3, dy: 3), 182))
    context.setStrokeColor(colour(0xffffff, 0.14))
    context.setLineWidth(6)
    context.strokePath()
    drawSwitch(context, at: CGPoint(x: 512, y: 672), on: true)
    drawSwitch(context, at: CGPoint(x: 512, y: 352), on: false)
    return context.makeImage()!
}

func fail(_ words: String) -> Never {
    FileHandle.standardError.write(Data("make-icon: \(words)\n".utf8))
    exit(1)
}

guard CommandLine.arguments.count == 2 else { fail("usage: make-icon.swift FILE.icns") }
let folder = FileManager.default.temporaryDirectory.appendingPathComponent("\(UUID().uuidString).iconset")
defer { try? FileManager.default.removeItem(at: folder) }
do {
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    for points in [16, 32, 128, 256, 512] {
        for scale in [1, 2] {
            let name = "icon_\(points)x\(points)\(scale == 2 ? "@2x" : "").png"
            let file = folder.appendingPathComponent(name) as CFURL
            let kind = UTType.png.identifier as CFString
            guard let output = CGImageDestinationCreateWithURL(file, kind, 1, nil) else { fail("no \(name)") }
            CGImageDestinationAddImage(output, picture(pixels: points * scale), nil)
            guard CGImageDestinationFinalize(output) else { fail("cannot write \(name)") }
        }
    }
    let iconutil = Process()
    iconutil.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
    iconutil.arguments = ["-c", "icns", folder.path, "-o", CommandLine.arguments[1]]
    try iconutil.run()
    iconutil.waitUntilExit()
    guard iconutil.terminationStatus == 0 else { fail("iconutil ended with \(iconutil.terminationStatus)") }
} catch {
    fail("\(error)")
}
