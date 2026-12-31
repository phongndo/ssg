import AppKit

typealias Rect = NSRect

// A single grid measures the whole window. Extra height opens up the rows
// until they reach a comfortable size, then goes to the interactive preview.
struct Grid {
  static let minimum = NSSize(width: 640, height: 364)
  static let initial = NSSize(width: 752, height: 484)
  static let titleSize: CGFloat = 16
  static let textSize: CGFloat = 13

  let size: NSSize
  let sidebar: CGFloat
  let sideInset: CGFloat
  let inset: CGFloat
  let spacing: CGFloat
  let header: CGFloat
  let rowHeight: CGFloat
  let cardWidth: CGFloat
  let column: CGFloat

  init(_ size: NSSize) {
    self.size = size
    let wider = max(0, size.width - Self.minimum.width)
    let taller = max(0, size.height - Self.minimum.height)
    sidebar = 176 + min(36, floor(wider / 7))
    sideInset = 12 + min(4, floor(wider / 32))
    let margin = 16 + min(12, floor(wider / 24))
    inset = 12 + min(6, floor(min(taller, wider) / 32))
    spacing = 12 + min(8, floor(taller / 24))
    header = 44 + min(12, floor(taller / 14))
    // Keep the fractional increment until each row edge is placed. Otherwise
    // the last row jumps by four points at a time during a live drag.
    rowHeight = 38 + min(10, taller / 16)
    cardWidth = min(880, size.width - sidebar - 2 * margin)
    column = max(220, min(300, floor((cardWidth - 2 * inset) / 2)))
  }

  var side: Rect { Rect(x: 0, y: 0, width: sidebar - 1, height: size.height) }
  var divider: Rect { Rect(x: side.maxX, y: 0, width: 1, height: size.height) }
  var body: Rect { Rect(x: sidebar, y: 0, width: size.width - sidebar, height: size.height) }
  var bottom: CGFloat { size.height - spacing - 4 }
  var section: Rect {
    Rect(
      x: floor((body.width - cardWidth) / 2), y: header, width: cardWidth,
      height: (4 * rowHeight).rounded())
  }
  var title: Rect {
    Rect(x: section.minX + inset, y: 0, width: cardWidth - 2 * inset, height: 40)
  }
  var lower: Rect {
    let y = section.maxY + spacing
    return Rect(x: section.minX, y: y, width: cardWidth, height: bottom - y)
  }
  var preview: Rect {
    Rect(
      x: inset, y: row(0).maxY, width: cardWidth - 2 * inset,
      height: lower.height - row(0).maxY - inset
    )
  }
  var setup: Rect {
    var rect = lower
    rect.size.height = min(rect.height, 168)
    return rect
  }
  var message: Rect {
    Rect(x: inset, y: row(0).maxY, width: cardWidth - 2 * inset, height: 48)
  }
  func action(primary: Bool) -> Rect {
    let width = floor((message.width - spacing) / 2)
    return Rect(
      x: primary ? message.maxX - width : message.minX,
      y: setup.height - inset - 32, width: width, height: 32)
  }
  func row(_ index: Int, height: CGFloat? = nil) -> Rect {
    let h = height ?? rowHeight
    let top = (CGFloat(index) * h).rounded()
    let bottom = (CGFloat(index + 1) * h).rounded()
    return Rect(x: inset, y: top, width: cardWidth - 2 * inset, height: bottom - top)
  }
  func controls(_ index: Int) -> Rect {
    row(index).divided(atDistance: column, from: .maxXEdge).slice
  }
  func label(_ index: Int) -> Rect {
    row(index).divided(atDistance: column + spacing, from: .maxXEdge).remainder
  }
  func shortcutHeight(count: Int) -> CGFloat {
    min(46, (size.height - header - 44) / CGFloat(count))
  }
  func shortcuts(count: Int) -> Rect {
    var rect = section
    rect.size.height = (CGFloat(count) * shortcutHeight(count: count)).rounded()
    return rect
  }

  var search: Rect {
    Rect(x: sideInset, y: header, width: side.width - 2 * sideInset, height: row(0).height)
  }
  var profile: Rect {
    Rect(x: sideInset, y: search.maxY, width: search.width, height: row(1).height + 10)
  }
  var links: Rect {
    Rect(
      x: sideInset, y: profile.maxY + 2, width: search.width,
      height: (rowHeight * CGFloat(Page.allCases.count)).rounded())
  }
  func link(_ index: Int) -> Rect {
    Rect(x: 0, y: row(index).minY + 2, width: links.width, height: row(index).height - 4)
  }
  var copy: Rect {
    Rect(x: sideInset, y: bottom - 28, width: search.width, height: 32)
  }
}

typealias Placement = (Grid) -> Rect

extension NSRect {
  func centered(height: CGFloat) -> Rect {
    Rect(x: minX, y: (midY - height / 2).rounded(), width: width, height: height)
  }
}

extension NSColor {
  convenience init(rgb: Int) {
    self.init(
      srgbRed: CGFloat((rgb >> 16) & 255) / 255,
      green: CGFloat((rgb >> 8) & 255) / 255,
      blue: CGFloat(rgb & 255) / 255, alpha: 1)
  }

  static func surface(dark: Int, light: Int) -> NSColor {
    NSColor(name: nil) { appearance in
      NSColor(rgb: appearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua ? dark : light)
    }
  }
}

extension NSRect {
  func rounded(_ radius: CGFloat) -> NSBezierPath {
    NSBezierPath(roundedRect: self, xRadius: radius, yRadius: radius)
  }

  func fill(_ color: NSColor, radius: CGFloat = 0) {
    color.setFill()
    rounded(radius).fill()
  }

  func outline(_ color: NSColor, radius: CGFloat, width: CGFloat = 1) {
    let path = insetBy(dx: width / 2, dy: width / 2).rounded(max(0, radius - width / 2))
    path.lineWidth = width
    color.setStroke()
    path.stroke()
  }
}

@MainActor
func symbol(_ name: String, in frame: Rect, color: NSColor = .white) {
  guard
    let image = NSImage(systemSymbolName: name, accessibilityDescription: nil)?
      .withSymbolConfiguration(.init(paletteColors: [color]))
  else { return }
  let ratio = min(frame.width / image.size.width, frame.height / image.size.height)
  let width = image.size.width * ratio
  let height = image.size.height * ratio
  let box = Rect(
    x: frame.midX - width / 2, y: frame.midY - height / 2, width: width, height: height)
  image.draw(
    in: box, from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
}

@MainActor
func caption(
  _ text: String, in frame: Rect, size: CGFloat = Grid.textSize, weight: NSFont.Weight = .regular,
  color: NSColor = .labelColor, centered: Bool = false
) {
  let attrs: [NSAttributedString.Key: Any] = [
    .font: NSFont.systemFont(ofSize: size, weight: weight), .foregroundColor: color,
  ]
  let extent = (text as NSString).size(withAttributes: attrs)
  let point = NSPoint(
    x: centered ? frame.midX - extent.width / 2 : frame.minX,
    y: (frame.midY - extent.height / 2).rounded())
  (text as NSString).draw(at: point, withAttributes: attrs)
}

// Keep keyboard handling, target/action and VoiceOver on native buttons, even
// for the small layout diagrams and sample windows.
class ActionButton: NSButton {
  convenience init(label: String, onClick: @escaping () -> Void) {
    self.init(title: label, target: nil, action: nil)
    self.onClick = onClick
    setAccessibilityLabel(label)
    target = self
    action = #selector(ActionButton.clicked)
    bezelStyle = .rounded
    font = .systemFont(ofSize: Grid.textSize)
  }
  var onClick: (() -> Void)?
  var isChosen = false
  var paint: ((Rect) -> Void)? {
    didSet {
      isBordered = paint == nil
      needsDisplay = true
    }
  }
  @objc func clicked() { onClick?() }
  override var isFlipped: Bool { true }

  override func draw(_ dirtyRect: Rect) {
    guard let paint else {
      super.draw(dirtyRect)
      return
    }
    paint(bounds)
    if isHighlighted { bounds.fill(.labelColor.withAlphaComponent(0.09), radius: 7) }
  }
}

class Canvas: NSView {
  override var isFlipped: Bool { true }
  var fill: NSColor = .clear
  var radius: CGFloat = 0

  override func draw(_ dirtyRect: Rect) {
    bounds.fill(fill, radius: radius)
  }

  // Keep controls mounted while resizing. A placement is evaluated against
  // the current size instead of rebuilding a page for every drag event.
  private var placements: [(Grid) -> Void] = []

  func arrange(_ grid: Grid) {
    for place in placements { place(grid) }
  }

  func position(_ view: NSView, _ frame: @escaping Placement) {
    placements.append { grid in
      let next = frame(grid)
      if view.frame != next { view.frame = next }
      (view as? Canvas)?.arrange(grid)
    }
  }

  @discardableResult
  func put<T: NSView>(_ v: T, _ frame: @escaping Placement) -> T {
    addSubview(v)
    position(v, frame)
    return v
  }

  func clear() {
    placements.removeAll()
    for v in subviews { v.removeFromSuperview() }
  }

  // AppKit reserves two points on each side of a label. Keep wrapping in
  // sync with the available width, including when dragging back to minimum.
  func positionText(_ field: NSTextField, _ frame: @escaping Placement) {
    position(field) { grid in
      let box = frame(grid).insetBy(dx: -2, dy: 0)
      // During a live drag the intrinsic size can still reflect the previous
      // line break. Measure against the new width before moving the field.
      let measure = Rect(x: 0, y: 0, width: box.width, height: .greatestFiniteMagnitude)
      let size = field.cell?.cellSize(forBounds: measure) ?? field.intrinsicContentSize
      return box.centered(height: ceil(size.height))
    }
  }

  @discardableResult
  func text(
    _ string: String, _ frame: @escaping Placement, size: CGFloat = Grid.textSize,
    weight: NSFont.Weight = .regular,
    color: NSColor = .labelColor, align: NSTextAlignment = .left
  ) -> NSTextField {
    let field = NSTextField(wrappingLabelWithString: string)
    field.font = NSFont.systemFont(ofSize: size, weight: weight)
    field.textColor = color
    field.alignment = align
    addSubview(field)
    positionText(field, frame)
    return field
  }

  func panel(_ frame: @escaping Placement) -> Canvas {
    let card = put(Canvas(), frame)
    card.fill = .surface(dark: 0x171718, light: 0xFFFFFF)
    card.radius = 12
    return card
  }

  func rule(_ row: @escaping Placement) {
    put(Canvas()) { grid in
      var line = row(grid)
      line.size.height = 1
      return line
    }.fill = .labelColor.withAlphaComponent(0.09)
  }

  @discardableResult
  func segments(
    _ choices: [String], selected: Int, name: String, in frame: @escaping Placement,
    target: AnyObject, action: Selector
  ) -> NSSegmentedControl {
    let picker = NSSegmentedControl(
      labels: choices, trackingMode: .selectOne, target: target, action: action)
    picker.font = .systemFont(ofSize: Grid.textSize)
    picker.segmentDistribution = .fillEqually
    picker.setAccessibilityLabel(name)
    picker.selectedSegment = selected
    return put(picker) { frame($0).centered(height: 30) }
  }

  @discardableResult
  func button(_ title: String, _ frame: @escaping Placement, _ action: @escaping () -> Void)
    -> ActionButton
  {
    let b = ActionButton(label: title, onClick: action)
    return put(b, frame)
  }

  // Changing a selection keeps keyboard and accessibility focus on the same
  // button. Each panel has a single set of illustrated choices.
  func choice(
    _ title: String, _ frame: @escaping Placement, selected: Bool, action: @escaping () -> Void,
    paint: @escaping (Rect, Bool) -> Void
  ) -> ActionButton {
    let button = button(title, frame) {}
    button.isChosen = selected
    button.setAccessibilityValue(selected ? "Selected" : "")
    button.paint = { [weak button] box in paint(box, button?.isChosen == true) }
    button.onClick = { [weak self, weak button] in
      guard let self, let button else { return }
      for case let item as ActionButton in subviews {
        item.isChosen = item === button
        item.setAccessibilityValue(item === button ? "Selected" : "")
        item.needsDisplay = true
      }
      action()
    }
    return button
  }
}

final class SettingSlider: NSSlider {
  var onChange: ((Double) -> Void)?
  var onBeginDrag: (() -> Void)?
  var onEndDrag: (() -> Void)?

  override func mouseDown(with event: NSEvent) {
    onBeginDrag?()
    super.mouseDown(with: event)
    onEndDrag?()
  }

  var step = 1.0
  @objc func updateValue() { onChange?(doubleValue) }

  private func adjust(by increment: Double) -> Bool {
    guard isEnabled else { return false }
    doubleValue = min(maxValue, max(minValue, doubleValue + increment))
    updateValue()
    return true
  }

  override func accessibilityPerformIncrement() -> Bool { adjust(by: step) }
  override func accessibilityPerformDecrement() -> Bool { adjust(by: -step) }

  override func keyDown(with event: NSEvent) {
    switch event.specialKey {
    case .leftArrow, .downArrow: _ = adjust(by: -step)
    case .rightArrow, .upArrow: _ = adjust(by: step)
    default: super.keyDown(with: event)
    }
  }
}

extension Canvas {
  func label(_ name: String, row: Int) {
    text(name, { $0.label(row) })
  }

  @discardableResult
  func slider(
    _ name: String, row: Int, value: Double, range: ClosedRange<Double>,
    step: Double = 1, enabled: Bool = true, change: @escaping (Double) -> Void
  ) -> SettingSlider {
    label(name, row: row)
    let valueLabel = text(
      "0 pt", { $0.controls(row).divided(atDistance: 50, from: .maxXEdge).slice },
      color: .secondaryLabelColor, align: .right)
    valueLabel.font = .monospacedDigitSystemFont(ofSize: Grid.textSize, weight: .regular)
    valueLabel.setAccessibilityElement(false)
    let slider = SettingSlider(
      value: value, minValue: range.lowerBound, maxValue: range.upperBound,
      target: nil, action: #selector(SettingSlider.updateValue))
    slider.target = slider
    slider.step = step
    slider.setAccessibilityLabel(name)
    slider.isContinuous = true
    slider.isEnabled = enabled
    func display(_ v: Double, on control: NSSlider) {
      let label = "\(v.formatted()) pt"
      valueLabel.stringValue = label
      control.setAccessibilityValueDescription(label)
    }
    display(value, on: slider)
    slider.onChange = { [weak slider] v in
      guard let slider else { return }
      let snapped = (v / step).rounded() * step
      slider.doubleValue = snapped
      display(snapped, on: slider)
      change(snapped)
    }
    return put(slider) {
      $0.controls(row).divided(atDistance: 56, from: .maxXEdge).remainder.centered(height: 22)
    }
  }
}
