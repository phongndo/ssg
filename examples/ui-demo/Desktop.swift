import AppKit

struct Swatch {
  let name: String
  let rgb: Int
  var color: NSColor { NSColor(rgb: rgb) }
  var hex: String { String(format: "#%06X", rgb) }

  static let palette = [
    Swatch(name: "White", rgb: 0xFFFFFF), Swatch(name: "Red", rgb: 0xFF5B44),
    Swatch(name: "Orange", rgb: 0xFF9F0A), Swatch(name: "Yellow", rgb: 0xFFD60A),
    Swatch(name: "Green", rgb: 0x32D673), Swatch(name: "Blue", rgb: 0x3297FF),
  ]
}

extension Layout {
  @MainActor func drawChoice(in box: Rect, selected: Bool) {
    let picture = box.insetBy(dx: 4, dy: 4).divided(atDistance: box.height - 28, from: .minYEdge)
      .slice
    NSGradient(starting: NSColor(rgb: 0x526274), ending: NSColor(rgb: 0x28323D))?
      .draw(in: picture.rounded(8), angle: 35)
    for (i, tile) in tiles(in: picture, gap: 5, columns: 3, selected: 0) {
      tile.fill(NSColor(rgb: i == 0 ? 0x22262D : 0x343A42), radius: 4)
      tile.outline(.white.withAlphaComponent(i == 0 ? 0.85 : 0.25), radius: 4)
      for dot in 0..<3 {
        Rect(x: tile.minX + 5 + CGFloat(dot * 4), y: tile.minY + 5, width: 2, height: 2)
          .fill(.white.withAlphaComponent(0.55), radius: 1)
      }
    }
    if selected {
      picture.insetBy(dx: -3, dy: -3).outline(.controlAccentColor, radius: 11, width: 2)
    }
    caption(
      menuTitle, in: Rect(x: 0, y: picture.maxY + 4, width: box.width, height: 20),
      weight: selected ? .semibold : .regular,
      color: selected ? .labelColor : .secondaryLabelColor, centered: true)
  }
}

// Native button activation remains available to the keyboard and VoiceOver.
// Only a pointer drag across distinct, visible tiles can change the order.
private final class SampleButton: ActionButton {
  var app = SampleWindow.finder
  private var origin: NSPoint?
  private var dragging = false
  override var mouseDownCanMoveWindow: Bool { false }

  override func mouseDown(with event: NSEvent) {
    guard let desk = superview as? Desktop, desk.simulation.canSwap(app) else {
      super.mouseDown(with: event)
      return
    }
    origin = event.locationInWindow
    window?.makeFirstResponder(self)
    isHighlighted = true
  }

  override func mouseDragged(with event: NSEvent) {
    guard let origin, let desk = superview as? Desktop else { return }
    let point = event.locationInWindow
    if !dragging && hypot(point.x - origin.x, point.y - origin.y) < 4 { return }
    dragging = true
    isHighlighted = false
    desk.previewSwap(from: app, at: desk.convert(point, from: nil))
  }

  override func mouseUp(with event: NSEvent) {
    guard origin != nil, let desk = superview as? Desktop else { return }
    let swap = dragging
    desk.cancelDrag()
    if swap {
      desk.simulation.drop(
        app, at: desk.convert(event.locationInWindow, from: nil), in: desk.bounds)
      desk.redraw()
    } else if bounds.contains(convert(event.locationInWindow, from: nil)) {
      performClick(nil)
    }
  }

  func resetDrag() {
    origin = nil
    dragging = false
    isHighlighted = false
  }

  override func cancelOperation(_ sender: Any?) {
    if origin != nil {
      (superview as? Desktop)?.cancelDrag()
    } else {
      super.cancelOperation(sender)
    }
  }

  override func accessibilityCustomActions() -> [NSAccessibilityCustomAction]? {
    guard let desk = superview as? Desktop, desk.simulation.canSwap(app) else { return nil }
    let source = app
    return desk.subviews.compactMap { view in
      guard let target = (view as? SampleButton)?.app, target != source,
        desk.simulation.current.isManaged(target)
      else { return nil }
      return NSAccessibilityCustomAction(name: "Swap with \(target.rawValue)") { [weak desk] in
        guard let desk else { return false }
        return desk.swap(source, with: target)
      }
    }
  }
}

final class Desktop: Canvas {
  private let icons: [SampleWindow: NSImage] = Dictionary(
    uniqueKeysWithValues: SampleWindow.allCases.compactMap { app in
      guard let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: app.bundle) else {
        return nil
      }
      return (app, NSWorkspace.shared.icon(forFile: url.path))
    })
  var simulation = Simulation()
  var layout: Layout {
    get { simulation.current.layout }
    set { simulation.edit { $0.layout = newValue } }
  }
  var gap: Int {
    get { simulation.current.gap }
    set { simulation.edit { $0.gap = newValue } }
  }
  var columns: Int {
    get { simulation.current.columns }
    set { simulation.edit { $0.columns = newValue } }
  }
  private var swapPreview: SampleWindow? {
    didSet {
      guard oldValue != swapPreview else { return }
      for case let button as SampleButton in subviews
      where button.app == simulation.selected || button.app == oldValue || button.app == swapPreview
      {
        button.needsDisplay = true
      }
    }
  }
  var highlight = false
  var swatch = Swatch.palette[0]
  var thickness = 2.0
  var corner = 12

  var lua: String {
    let style = layout == .split ? "bsp" : layout.rawValue.lowercased()
    let width = String(format: "%g", thickness)
    let outline =
      highlight
      ? "ssg.highlight { color = \"\(swatch.hex)\", width = \(width), radius = \(corner) }"
      : "ssg.highlight(false)"
    return """
      local tile = require("ssg.tile")
      tile.setup { layout = "\(style)", gap = \(gap), columns = \(columns) }
      \(outline)
      """
  }

  override func draw(_ dirtyRect: Rect) {
    NSGradient(starting: NSColor(rgb: 0x526274), ending: NSColor(rgb: 0x28323D))?
      .draw(in: bounds.rounded(11), angle: 25)
  }

  func previewSwap(from source: SampleWindow, at point: NSPoint) {
    swapPreview = simulation.swapTarget(from: source, at: point, in: bounds)
  }

  func swap(_ source: SampleWindow, with target: SampleWindow) -> Bool {
    guard let frame = geometry.first(where: { $0.0 == target })?.1 else { return false }
    let point = NSPoint(x: frame.midX, y: frame.midY)
    guard simulation.swapTarget(from: source, at: point, in: bounds) == target else { return false }
    simulation.drop(source, at: point, in: bounds)
    redraw()
    return true
  }

  func cancelDrag() {
    swapPreview = nil
    for case let button as SampleButton in subviews { button.resetDrag() }
  }

  private var geometry: [(SampleWindow, Rect)] {
    simulation.current.geometry(in: bounds, selected: simulation.selected)
  }

  override func arrange(_ grid: Grid) {
    // Live resize only moves existing tiles. Their actions and accessible
    // labels stay intact until the sample layout or focused app changes.
    for (tile, (_, frame)) in zip(subviews, geometry) where tile.frame != frame {
      tile.frame = frame
    }
  }

  func redraw() {
    let tiles = geometry
    // Keep the buttons alive when a slider moves or a sample window gets focus.
    if subviews.count != tiles.count {
      clear()
      for _ in tiles { addSubview(SampleButton(label: "") {}) }
    }
    let front =
      simulation.current.isManaged(simulation.selected)
      ? simulation.selected : simulation.current.managed.first
    for (view, (id, frame)) in zip(subviews, tiles) {
      guard let tile = view as? SampleButton else { continue }
      let name = id.rawValue
      let icon = icons[id]
      let active = id == simulation.selected
      let floating = !simulation.current.isManaged(id)
      let swap = simulation.canSwap(id)
      tile.app = id
      tile.frame = frame
      tile.setAccessibilityLabel(name)
      tile.setAccessibilityValue(
        (active ? "Focused" : "Not focused") + (floating ? ", floating" : ""))
      let hint = active ? "Focus the next sample window" : "Focus \(name)"
      tile.toolTip = hint + (swap ? ". Drag onto another tile to swap." : "")
      tile.onClick = { [weak self] in
        self?.simulation.selected = active ? id.next : id
        self?.redraw()
      }
      tile.paint = { [weak self] box in
        guard let self else { return }
        // The native overlay moves from the focused window to the drop
        // target, so only one window should ever have a white outline.
        let outlined = active && highlight && !simulation.paused && swapPreview == nil
        // Scale into the small tile so the full range is visible, even in Split.
        let r = outlined ? CGFloat(corner) * min(1, min(box.width, box.height) / 128) : 7
        // Leave room for the app icon when both gap and width are at their maxima.
        let stroke = max(0.5, thickness * min(1, (box.height - 22) / 24))
        box.fill(NSColor(rgb: floating ? 0x454D59 : active ? 0x1A1C20 : 0x282C32), radius: r)
        box.outline(
          outlined ? swatch.color : .white.withAlphaComponent(0.15),
          radius: r, width: outlined ? stroke : 0.75)
        if swapPreview == id {
          box.fill(.white.withAlphaComponent(0.15), radius: r)
          box.outline(.white, radius: r, width: 2)
        }
        let behind = layout == .stack && !floating && id != front
        let width = (name as NSString).size(withAttributes: [
          .font: NSFont.systemFont(ofSize: Grid.textSize, weight: active ? .semibold : .regular)
        ]).width
        let x =
          behind
          ? ((bounds.width * 0.14 - 20) / 2).rounded() : (box.midX - (width + 25) / 2).rounded()
        icon?.draw(
          in: Rect(x: x, y: box.midY - 10, width: 20, height: 20),
          from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
        guard !behind else { return }
        caption(
          name, in: box.offsetBy(dx: x + 25, dy: 0), weight: active ? .semibold : .regular,
          color: .white.withAlphaComponent(active ? 1 : 0.78))
      }
    }
  }
}
