// Renders the GTA Plus app icon (1024x1024 PNG) to the path given as the first argument.
import AppKit

let S: CGFloat = 1024
let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(S), pixelsHigh: Int(S), bitsPerSample: 8,
                           samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                           bytesPerRow: 0, bitsPerPixel: 0)!
NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
let cg = NSGraphicsContext.current!.cgContext
func rgb(_ h: UInt32, _ a: CGFloat = 1) -> CGColor {
    CGColor(red: CGFloat(h >> 16 & 255) / 255, green: CGFloat(h >> 8 & 255) / 255, blue: CGFloat(h & 255) / 255, alpha: a)
}
let space = CGColorSpaceCreateDeviceRGB()

// macOS icon grid: 824pt squircle centred on the 1024 canvas, with a soft drop shadow.
let tile = CGRect(x: 100, y: 100, width: 824, height: 824)
let shape = CGPath(roundedRect: tile, cornerWidth: 185, cornerHeight: 185, transform: nil)
cg.saveGState()
cg.setShadow(offset: CGSize(width: 0, height: -12), blur: 28, color: rgb(0x000000, 0.45))
cg.addPath(shape); cg.setFillColor(rgb(0x1a0b2e)); cg.fillPath()
cg.restoreGState()
cg.saveGState()
cg.addPath(shape); cg.clip()

// Sunset sky.
let sky = CGGradient(colorsSpace: space, colors: [rgb(0x140a2b), rgb(0x4a1a6b), rgb(0xc2306f), rgb(0xff7a3d), rgb(0xffc15a)] as CFArray,
                     locations: [0, 0.3, 0.58, 0.82, 1])!
cg.drawLinearGradient(sky, start: CGPoint(x: 0, y: 924), end: CGPoint(x: 0, y: 330), options: [.drawsAfterEndLocation])

// Striped retro sun sitting on the horizon.
let sunC = CGPoint(x: 512, y: 380), sunR: CGFloat = 250
cg.saveGState()
cg.addEllipse(in: CGRect(x: sunC.x - sunR, y: sunC.y - sunR, width: sunR * 2, height: sunR * 2)); cg.clip()
var y = sunC.y - sunR
var gap: CGFloat = 4
let bands = CGMutablePath()
while y < sunC.y + 40 { bands.addRect(CGRect(x: 0, y: y, width: S, height: gap)); y += gap + 26; gap += 3 }
cg.addRect(CGRect(x: 0, y: 0, width: S, height: S)); cg.addPath(bands); cg.clip(using: .evenOdd)
let sun = CGGradient(colorsSpace: space, colors: [rgb(0xffe27a), rgb(0xff8a3d), rgb(0xe8306f)] as CFArray, locations: [0, 0.5, 1])!
cg.drawLinearGradient(sun, start: CGPoint(x: 0, y: sunC.y + sunR), end: CGPoint(x: 0, y: sunC.y - sunR), options: [])
cg.restoreGState()

// Skyline and ground.
let dark = rgb(0x12061f)
cg.setFillColor(dark)
let blocks: [(CGFloat, CGFloat, CGFloat)] = [(100, 60, 300), (150, 40, 360), (185, 55, 320), (330, 35, 345), (360, 50, 400),
    (405, 30, 330), (600, 45, 350), (640, 28, 430), (665, 50, 370), (710, 40, 335), (835, 60, 315), (880, 44, 350)]
for (x, w, h) in blocks { cg.fill(CGRect(x: x, y: 250, width: w, height: h - 250)) }
cg.fill(CGRect(x: 0, y: 0, width: S, height: 300))

// Palm trees.
func palm(_ base: CGPoint, _ height: CGFloat, _ lean: CGFloat, _ scale: CGFloat) {
    let top = CGPoint(x: base.x + lean, y: base.y + height)
    let trunk = CGMutablePath()
    trunk.move(to: CGPoint(x: base.x - 13 * scale, y: base.y))
    trunk.addQuadCurve(to: CGPoint(x: top.x - 5 * scale, y: top.y), control: CGPoint(x: base.x + lean * 0.15, y: base.y + height * 0.6))
    trunk.addLine(to: CGPoint(x: top.x + 5 * scale, y: top.y))
    trunk.addQuadCurve(to: CGPoint(x: base.x + 13 * scale, y: base.y), control: CGPoint(x: base.x + lean * 0.15 + 22 * scale, y: base.y + height * 0.6))
    cg.addPath(trunk); cg.fillPath()
    let fronds: [(CGFloat, CGFloat)] = [(160, 150), (130, 170), (100, 140), (60, 160), (25, 150), (-5, 120), (200, 120)]
    for (deg, len) in fronds {
        let a = deg * .pi / 180, l = len * scale
        let tip = CGPoint(x: top.x + cos(a) * l, y: top.y + sin(a) * l * 0.55 - l * 0.35)
        let mid = CGPoint(x: top.x + cos(a) * l * 0.55, y: top.y + sin(a) * l * 0.45 + 18 * scale)
        let n = CGPoint(x: -sin(a) * 16 * scale, y: cos(a) * 16 * scale)
        let f = CGMutablePath()
        f.move(to: top)
        f.addQuadCurve(to: tip, control: CGPoint(x: mid.x + n.x, y: mid.y + n.y))
        f.addQuadCurve(to: top, control: CGPoint(x: mid.x - n.x * 0.4, y: mid.y - n.y * 0.4 - 10 * scale))
        cg.addPath(f); cg.fillPath()
    }
}
palm(CGPoint(x: 235, y: 280), 430, -40, 1.25)
palm(CGPoint(x: 800, y: 280), 360, 45, 1.05)
palm(CGPoint(x: 900, y: 280), 260, 25, 0.8)

// Road vanishing to the sun.
let road = CGMutablePath()
road.move(to: CGPoint(x: 230, y: 100)); road.addLine(to: CGPoint(x: 492, y: 300))
road.addLine(to: CGPoint(x: 532, y: 300)); road.addLine(to: CGPoint(x: 794, y: 100)); road.closeSubpath()
cg.addPath(road); cg.setFillColor(rgb(0x2a1440)); cg.fillPath()
cg.setFillColor(rgb(0xffc15a))
for (y0, h, w) in [(110.0, 50.0, 18.0), (190.0, 34.0, 12.0), (248.0, 22.0, 8.0), (284.0, 10.0, 4.0)] as [(CGFloat, CGFloat, CGFloat)] {
    cg.fill(CGRect(x: 512 - w / 2, y: y0, width: w, height: h))
}

// "SA" wordmark with a plus.
func text(_ s: String, _ size: CGFloat, _ at: CGPoint, _ color: NSColor, stroke: NSColor? = nil) {
    var attrs: [NSAttributedString.Key: Any] = [.font: NSFont.systemFont(ofSize: size, weight: .black), .foregroundColor: color,
                                                .kern: -size * 0.04]
    if let stroke { attrs[.strokeColor] = stroke; attrs[.strokeWidth] = 9 }
    let str = NSAttributedString(string: s, attributes: attrs)
    let sz = str.size()
    str.draw(at: CGPoint(x: at.x - sz.width / 2, y: at.y))
}
cg.setShadow(offset: CGSize(width: 0, height: -8), blur: 22, color: rgb(0x000000, 0.55))
text("SA", 300, CGPoint(x: 492, y: 560), .white)
cg.setShadow(offset: .zero, blur: 0, color: nil)
let plus = CGRect(x: 700, y: 735, width: 130, height: 130)
cg.setFillColor(rgb(0xff4f7b)); cg.fillEllipse(in: plus)
cg.setFillColor(rgb(0xffffff))
cg.fill(CGRect(x: plus.midX - 11, y: plus.midY - 40, width: 22, height: 80))
cg.fill(CGRect(x: plus.midX - 40, y: plus.midY - 11, width: 80, height: 22))

// Subtle glass highlight on the top edge.
let hl = CGGradient(colorsSpace: space, colors: [rgb(0xffffff, 0.18), rgb(0xffffff, 0)] as CFArray, locations: [0, 1])!
cg.drawLinearGradient(hl, start: CGPoint(x: 0, y: 924), end: CGPoint(x: 0, y: 700), options: [])
cg.restoreGState()

NSGraphicsContext.current = nil
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: CommandLine.arguments[1]))
