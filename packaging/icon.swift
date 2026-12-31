// Rebuild from the checkout on macOS with xcrun swift packaging/icon.swift
import AppKit

func color(_ hex: Int) -> NSColor {
  NSColor(
    srgbRed: CGFloat(hex >> 16) / 255, green: CGFloat(hex >> 8 & 255) / 255,
    blue: CGFloat(hex & 255) / 255, alpha: 1)
}

// Continuous corners on the standard 824-point macOS icon grid.
func tile(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat, _ r: CGFloat) -> NSBezierPath {
  let p = NSBezierPath()
  let k = r * 0.32
  p.move(to: NSPoint(x: x + r, y: y))
  p.line(to: NSPoint(x: x + w - r, y: y))
  p.curve(
    to: NSPoint(x: x + w, y: y + r), controlPoint1: NSPoint(x: x + w - k, y: y),
    controlPoint2: NSPoint(x: x + w, y: y + k))
  p.line(to: NSPoint(x: x + w, y: y + h - r))
  p.curve(
    to: NSPoint(x: x + w - r, y: y + h), controlPoint1: NSPoint(x: x + w, y: y + h - k),
    controlPoint2: NSPoint(x: x + w - k, y: y + h))
  p.line(to: NSPoint(x: x + r, y: y + h))
  p.curve(
    to: NSPoint(x: x, y: y + h - r), controlPoint1: NSPoint(x: x + k, y: y + h),
    controlPoint2: NSPoint(x: x, y: y + h - k))
  p.line(to: NSPoint(x: x, y: y + r))
  p.curve(
    to: NSPoint(x: x + r, y: y), controlPoint1: NSPoint(x: x, y: y + k),
    controlPoint2: NSPoint(x: x + k, y: y))
  p.close()
  return p
}

// Focal Point. Two layers frame the active window. Enlarge the dot
// slightly in the 16 and 32 pixel representations.
func paint(_ scale: CGFloat) {
  color(0x171819).setFill()
  tile(100, 100, 824, 824, 260).fill()

  let layer = NSBezierPath()
  layer.move(to: NSPoint(x: -277, y: 105))
  layer.line(to: NSPoint(x: 0, y: 249))
  layer.line(to: NSPoint(x: 277, y: 105))
  layer.line(to: NSPoint(x: 194, y: 61))
  layer.line(to: NSPoint(x: 0, y: 159))
  layer.line(to: NSPoint(x: -194, y: 61))
  layer.close()
  layer.lineJoinStyle = .round
  layer.lineWidth = 25

  NSGraphicsContext.saveGraphicsState()
  let g = NSGraphicsContext.current!.cgContext
  g.translateBy(x: 512, y: 512)
  color(0xf8f8f6).set()
  for _ in 0..<2 {
    layer.stroke()
    layer.fill()
    g.rotate(by: .pi)
  }
  let radius: CGFloat = scale <= 32.0 / 1024 ? 72 : 64
  color(0xff6048).setFill()
  NSBezierPath(ovalIn: NSRect(x: -radius, y: -radius, width: 2 * radius, height: 2 * radius)).fill()
  NSGraphicsContext.restoreGraphicsState()
}

let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
let dir = FileManager.default.temporaryDirectory.appendingPathComponent(
  UUID().uuidString + ".iconset")
try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: false)
defer { try? FileManager.default.removeItem(at: dir) }
for size in [16, 32, 128, 256, 512] {
  for ratio in [1, 2] {
    let pixels = size * ratio
    let scale = CGFloat(pixels) / 1024
    let bitmap = NSBitmapImageRep(
      bitmapDataPlanes: nil, pixelsWide: pixels, pixelsHigh: pixels,
      bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
      colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.saveGraphicsState()
    let g = NSGraphicsContext(bitmapImageRep: bitmap)!
    NSGraphicsContext.current = g
    g.cgContext.scaleBy(x: scale, y: scale)
    paint(scale)
    NSGraphicsContext.restoreGraphicsState()
    let suffix = ratio == 1 ? "" : "@2x"
    let file = dir.appendingPathComponent("icon_\(size)x\(size)\(suffix).png")
    try bitmap.representation(using: .png, properties: [:])!.write(to: file)
  }
}
let task = Process()
task.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
task.arguments = ["-c", "icns", dir.path, "-o", root.appendingPathComponent("ssg.icns").path]
try task.run()
task.waitUntilExit()
if task.terminationStatus != 0 { throw CocoaError(.fileWriteUnknown) }
