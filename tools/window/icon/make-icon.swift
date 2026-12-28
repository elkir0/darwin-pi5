// make-icon.swift: draws the application's icon: a disk with a small raspberry-coloured mark, on the
// project's dark square.
// SPDX-License-Identifier: MIT
//
//     swift tools/window/icon/make-icon.swift OUT.icns
//
// Core Graphics only, no window. The square is the one of assets/logo.svg, with the margins of the
// icons of macOS: 824 points in a picture of 1024. Nothing of Apple's nor of Raspberry Pi's.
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

/// The disk: a wide rounded slab of metal, a slot on its edge, and the mark of the project.
func drawDisk(_ context: CGContext) {
    let body = CGRect(x: 192, y: 392, width: 640, height: 264)
    context.saveGState()
    setShadow(context, drop: 14, blur: 28, alpha: 0.45)
    context.addPath(rounded(body, 72))
    context.setFillColor(colour(0xdfe3e8))
    context.fillPath()
    context.restoreGState()
    // A thin light edge along the top: the slab has a thickness.
    let edge = CGRect(x: 214, y: 622, width: 600, height: 16)
    context.addPath(CGPath(roundedRect: edge, cornerWidth: 8, cornerHeight: 8, transform: nil))
    context.setFillColor(colour(0xffffff, 0.7))
    context.fillPath()
    // The connector: a dark slot on the lower edge.
    let slot = CGRect(x: 432, y: 384, width: 160, height: 22)
    context.addPath(CGPath(roundedRect: slot, cornerWidth: 11, cornerHeight: 11, transform: nil))
    context.setFillColor(colour(0x0b0f14))
    context.fillPath()
    // The mark: one raspberry-coloured dot, as a light that says the disk is busy.
    context.saveGState()
    setShadow(context, drop: 0, blur: 12, alpha: 0.5)
    context.setFillColor(colour(0xc51a4a))
    context.fillEllipse(in: CGRect(x: 736, y: 432, width: 56, height: 56))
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
    drawDisk(context)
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
