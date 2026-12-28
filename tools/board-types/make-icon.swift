// make-icon.swift: draws the picture of the board for "About This Mac": a Raspberry Pi 5 seen from above.
// SPDX-License-Identifier: MIT
//
//     swift tools/board-types/make-icon.swift OUT.icns
//
// Drawn from the measures of the board's mechanical drawing (85 by 56 mm), in millimetres: no photograph, no logo.
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let space = CGColorSpace(name: CGColorSpace.sRGB)!

func colour(_ hexadecimal: Int, _ alpha: CGFloat = 1) -> CGColor {
    let parts = [16, 8, 0].map { CGFloat(hexadecimal >> $0 & 0xff) / 255 }
    return CGColor(colorSpace: space, components: parts + [alpha])!
}

/// The drawing: the origin at the lower left corner of the board, one unit a millimetre.
struct Board {
    let context: CGContext

    func shape(_ x: CGFloat, _ y: CGFloat, _ width: CGFloat, _ height: CGFloat, _ radius: CGFloat = 0.4) -> CGPath {
        CGPath(roundedRect: CGRect(x: x, y: y, width: width, height: height), cornerWidth: radius, cornerHeight: radius, transform: nil)
    }

    /// A part that stands on the board: a shadow under it, and a lighter top edge.
    func part(_ x: CGFloat, _ y: CGFloat, _ width: CGFloat, _ height: CGFloat, _ low: Int, _ high: Int, rise: CGFloat = 0.8, radius: CGFloat = 0.4) {
        let scale = context.ctm.a
        context.saveGState()
        context.setShadow(offset: CGSize(width: 0, height: -rise * scale), blur: rise * 1.6 * scale, color: colour(0x000000, 0.5))
        context.addPath(shape(x, y, width, height, radius))
        context.setFillColor(colour(low))
        context.fillPath()
        context.restoreGState()
        context.saveGState()
        context.addPath(shape(x, y, width, height, radius))
        context.clip()
        let shades = CGGradient(colorsSpace: space, colors: [colour(low), colour(high)] as CFArray, locations: [0, 1])!
        context.drawLinearGradient(shades, start: CGPoint(x: 0, y: y), end: CGPoint(x: 0, y: y + height), options: [])
        context.restoreGState()
    }

    func fill(_ x: CGFloat, _ y: CGFloat, _ width: CGFloat, _ height: CGFloat, _ value: Int, _ alpha: CGFloat = 1, radius: CGFloat = 0.2) {
        context.addPath(shape(x, y, width, height, radius))
        context.setFillColor(colour(value, alpha))
        context.fillPath()
    }

    func disc(_ x: CGFloat, _ y: CGFloat, _ radius: CGFloat, _ value: Int) {
        context.setFillColor(colour(value))
        context.fillEllipse(in: CGRect(x: x - radius, y: y - radius, width: 2 * radius, height: 2 * radius))
    }

    func draw() {
        part(0, 0, 85, 56, 0x12602f, 0x1d8a45, rise: 1.6, radius: 3)
        for (x, y) in [(3.5, 3.5), (61.5, 3.5), (3.5, 52.5), (61.5, 52.5)] as [(CGFloat, CGFloat)] {
            disc(x, y, 2.9, 0xd9b65c)
            disc(x, y, 1.45, 0x0a2c17)
        }
        // The 40 pins.
        part(7.1, 49.6, 50.8, 5.1, 0x15181c, 0x2b3037, rise: 1)
        for column in 0..<20 {
            for row in 0..<2 {
                fill(7.9 + CGFloat(column) * 2.54, 50.4 + CGFloat(row) * 2.54, 0.95, 0.95, 0xf1cf6d)
            }
        }
        // The processor under its metal lid, the memory beside it, RP1.
        part(20.5, 18.6, 17, 17, 0xaab3bd, 0xeef1f4, rise: 1, radius: 1)
        fill(22, 20.1, 14, 14, 0xffffff, 0.18, radius: 0.6)
        part(40.5, 20.6, 10, 14.5, 0x14171b, 0x2a2f36)
        part(55.2, 24, 11, 11, 0x14171b, 0x2a2f36)
        // The radio under its shield, the power chip.
        part(6.8, 36, 10.5, 9.2, 0xaeb6bf, 0xe6eaee)
        part(8.2, 14.6, 5.6, 5.6, 0x14171b, 0x2a2f36)
        // The flat cables: PCI Express at the left, the two of the cameras and the screens.
        part(1.4, 20.6, 3, 12.6, 0xe9e4d6, 0xfbf8ef, rise: 0.6)
        part(46.6, 1.6, 3, 13, 0xe9e4d6, 0xfbf8ef, rise: 0.6)
        part(52.4, 1.6, 3, 13, 0xe9e4d6, 0xfbf8ef, rise: 0.6)
        // The lower edge: USB-C, then the two micro HDMI.
        part(6.7, -1.2, 9, 7.4, 0x9aa3ad, 0xe8ecf0, radius: 1.2)
        part(22.4, -1, 6.6, 7.2, 0x9aa3ad, 0xe8ecf0, radius: 0.8)
        part(35.8, -1, 6.6, 7.2, 0x9aa3ad, 0xe8ecf0, radius: 0.8)
        // The right edge: Ethernet, USB 3 (blue), USB 2.
        part(66, 2.2, 21.4, 16.1, 0x98a1ab, 0xdfe4e9, rise: 1.4, radius: 0.8)
        part(70, 22.5, 17.6, 13.2, 0x98a1ab, 0xe8ecf0, rise: 1.4, radius: 0.8)
        fill(84.6, 24, 3, 10.2, 0x1f6fd1)
        part(70, 40.4, 17.6, 13.2, 0x98a1ab, 0xe8ecf0, rise: 1.4, radius: 0.8)
        fill(84.6, 41.9, 3, 10.2, 0x1b1e23)
        fill(84.6, 5.2, 2.8, 10.2, 0x1b1e23)
        // The light that says that the board is on.
        disc(2.2, 41.4, 0.75, 0x30d158)
    }
}

/// The board in the middle of the square, a little under its full width: the margins of macOS's own pictures.
func picture(_ pixels: Int) -> CGImage {
    let context = CGContext(
        data: nil, width: pixels, height: pixels, bitsPerComponent: 8, bytesPerRow: 0, space: space,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    )!
    let scale = CGFloat(pixels) / 98
    context.scaleBy(x: scale, y: scale)
    context.translateBy(x: (98 - 87.5) / 2, y: (98 - 56) / 2)
    Board(context: context).draw()
    return context.makeImage()!
}

guard CommandLine.arguments.count == 2 else {
    FileHandle.standardError.write(Data("usage: make-icon.swift OUT.icns\n".utf8))
    exit(2)
}
let out = URL(fileURLWithPath: CommandLine.arguments[1])
let sizes = [16, 32, 64, 128, 256, 512, 1024]
let destination = CGImageDestinationCreateWithURL(out as CFURL, UTType.icns.identifier as CFString, sizes.count, nil)!
for size in sizes {
    CGImageDestinationAddImage(destination, picture(size), nil)
}
guard CGImageDestinationFinalize(destination) else {
    FileHandle.standardError.write(Data("cannot write \(out.path)\n".utf8))
    exit(1)
}
