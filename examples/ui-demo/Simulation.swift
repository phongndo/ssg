// All window and display data in the demo are local examples. Keep this
// model independent of AppKit so it can be exercised without starting an app.
import CoreGraphics

enum SampleWindow: String, CaseIterable {
  case finder = "Finder"
  case notes = "Notes"
  case safari = "Safari"

  var bundle: String {
    switch self {
    case .finder: "com.apple.finder"
    case .notes: "com.apple.Notes"
    case .safari: "com.apple.Safari"
    }
  }

  var title: String {
    switch self {
    case .finder: "Downloads"
    case .notes: "Trip ideas"
    case .safari: "Start Page"
    }
  }

  var next: Self {
    let all = Self.allCases
    return all[(all.firstIndex(of: self)! + 1) % all.count]
  }
}

struct SampleRule {
  let app: SampleWindow
  let title: String?
  let tiles: Bool

  static let rules = [
    SampleRule(app: .finder, title: "Downloads", tiles: true),
    SampleRule(app: .finder, title: nil, tiles: false),
    SampleRule(app: .notes, title: nil, tiles: true),
  ]

  static func first(for app: SampleWindow, title: String) -> Int? {
    rules.firstIndex { $0.app == app && ($0.title == nil || $0.title == title) }
  }
}

enum Layout: String, CaseIterable {
  case stack = "Stack"
  case split = "Split (BSP)"
  case scroll = "Scroll"
  var menuTitle: String { self == .split ? "Split" : rawValue }
  var icon: String {
    switch self {
    case .stack: "square.on.square"
    case .split: "rectangle.split.2x1"
    case .scroll: "rectangle.split.3x1"
    }
  }

  // Shared by the layout chooser, the live preview and drop hit testing.
  func tiles(in frame: CGRect, gap g: CGFloat, columns: Int, selected: Int, count: Int = 3)
    -> [(Int, CGRect)]
  {
    guard count > 0 else { return [] }
    let r = frame.insetBy(dx: g, dy: g)
    if count == 1 { return [(0, r)] }
    switch self {
    case .stack:
      let dx = (r.width * 0.14).rounded()
      let dy = (r.height * 0.13).rounded()
      let tile = CGRect(
        x: r.minX, y: r.minY,
        width: r.width - dx * CGFloat(count - 1), height: r.height - dy * CGFloat(count - 1))
      return (0..<count).map { i in
        ((selected + i + 1) % count, tile.offsetBy(dx: dx * CGFloat(i), dy: dy * CGFloat(i)))
      }
    case .split:
      let w = ((r.width - g) / 2).rounded()
      let h = ((r.height - g) / 2).rounded()
      let x = r.minX + w + g
      let y = r.minY + h + g
      var tiles = [
        (0, CGRect(x: r.minX, y: r.minY, width: w, height: r.height)),
        (1, CGRect(x: x, y: r.minY, width: r.maxX - x, height: count == 2 ? r.height : h)),
      ]
      if count == 3 {
        tiles.append((2, CGRect(x: x, y: y, width: r.maxX - x, height: r.maxY - y)))
      }
      return tiles
    case .scroll:
      let visible = min(count, columns)
      let width = (r.width + g) / CGFloat(visible) - g
      let start = min(selected, count - visible)
      return (0..<visible).map { i in
        (
          start + i,
          CGRect(x: r.minX + CGFloat(i) * (width + g), y: r.minY, width: width, height: r.height)
        )
      }
    }
  }
}

struct Arrangement: Equatable {
  var layout = Layout.stack
  var gap = 10
  var columns = 2
  var order = SampleWindow.allCases
  var floating: Set<SampleWindow> = []
  var firstColumn: Int?

  func isManaged(_ app: SampleWindow) -> Bool {
    if floating.contains(app) { return false }
    guard let rule = SampleRule.first(for: app, title: app.title) else { return true }
    return SampleRule.rules[rule].tiles
  }

  var managed: [SampleWindow] { order.filter(isManaged) }

  func geometry(in bounds: CGRect, selected: SampleWindow) -> [(SampleWindow, CGRect)] {
    let tiled = managed
    var anchor = tiled.firstIndex(of: selected) ?? 0
    if layout == .scroll, let firstColumn, (firstColumn..<(firstColumn + columns)).contains(anchor)
    {
      anchor = firstColumn
    }
    let frames = layout.tiles(
      in: bounds, gap: 3 + CGFloat(gap) * 0.1875, columns: columns,
      selected: anchor, count: tiled.count)
    var result = frames.map { (tiled[$0.0], $0.1) }
    let floats = order.filter { !isManaged($0) }
    guard !floats.isEmpty else { return result }
    let width = min(158, (bounds.width - 24) / CGFloat(floats.count) - 6)
    let height = min(56, (bounds.height * 0.32).rounded())
    for (i, app) in floats.enumerated() {
      let offset = CGFloat(i) - CGFloat(floats.count - 1) / 2
      let x = (bounds.midX + offset * (width + 6) - width / 2).rounded()
      let y = tiled.isEmpty ? bounds.midY - height / 2 : bounds.minY + 5
      result.append((app, CGRect(x: x, y: y, width: width, height: height)))
    }
    return result
  }
}

struct Simulation {
  static let display = "Demo Display"
  var selected = SampleWindow.finder
  var paused = false
  private(set) var current = Arrangement()
  private var past: [Arrangement] = []
  private var future: [Arrangement] = []
  private var gapStart: Arrangement?

  init(layout: Layout = .stack) { current.layout = layout }

  var summary: String {
    "\(Self.display) · \(current.layout.menuTitle) · \(current.managed.count) managed"
  }

  var placement: String {
    let tiled = current.managed
    guard let position = tiled.firstIndex(of: selected) else { return "Floating" }
    return "\(current.layout.menuTitle) · \(position + 1) of \(tiled.count)"
  }

  var explanation: String {
    let match = SampleRule.first(for: selected, title: selected.title)
    if current.floating.contains(selected) {
      let policy = match.map { "rule \($0 + 1)" } ?? "the default layout"
      return "A manual float overrides \(policy). This window stays above the tiles."
    }
    switch match {
    case 0:
      return "Rule 1 tiles Downloads. It matches before rule 2, which floats other Finder windows."
    case 2: return "Rule 3 tiles all Notes windows. Neither Finder rule matches."
    default: return "No rule matches. Standard windows are tiled by default."
    }
  }

  var canUndo: Bool { !paused && !past.isEmpty }
  var canRedo: Bool { !paused && !future.isEmpty }

  private mutating func record(_ before: Arrangement) {
    guard current != before else { return }
    if past.count == 32 { past.removeFirst() }
    past.append(before)
    future.removeAll()
  }

  mutating func edit(_ change: (inout Arrangement) -> Void) {
    guard !paused else { return }
    let before = current
    change(&current)
    if gapStart == nil { record(before) }
  }

  // One scrub of a continuous slider is one undo step.
  mutating func beginGap() { gapStart = current }
  mutating func endGap() {
    guard let start = gapStart else { return }
    gapStart = nil
    record(start)
  }

  mutating func undo() {
    guard canUndo, let previous = past.popLast() else { return }
    future.append(current)
    current = previous
  }

  mutating func redo() {
    guard canRedo, let next = future.popLast() else { return }
    past.append(current)
    current = next
  }

  mutating func toggleFloating() {
    let app = selected
    edit {
      if $0.floating.contains(app) { $0.floating.remove(app) } else { $0.floating.insert(app) }
    }
  }

  func canSwap(_ app: SampleWindow) -> Bool {
    !paused && current.layout != .stack && current.isManaged(app)
      && current.managed.count > 1 && (current.layout != .scroll || current.columns > 1)
  }

  func swapTarget(from app: SampleWindow, at point: CGPoint, in bounds: CGRect) -> SampleWindow? {
    guard canSwap(app) else { return nil }
    let frames = current.geometry(in: bounds, selected: selected)
    guard frames.contains(where: { $0.0 == app }),
      let target = frames.last(where: { $0.1.contains(point) })?.0,
      target != app, current.isManaged(target)
    else { return nil }
    return target
  }

  mutating func drop(_ app: SampleWindow, at point: CGPoint, in bounds: CGRect) {
    guard let target = swapTarget(from: app, at: point, in: bounds),
      let from = current.order.firstIndex(of: app), let to = current.order.firstIndex(of: target)
    else { return }
    // Keep both columns in view when the focused window trades positions.
    let left = current.geometry(in: bounds, selected: selected).first?.0
    edit { arrangement in
      if arrangement.layout == .scroll, let left {
        arrangement.firstColumn = arrangement.managed.firstIndex(of: left)
      }
      arrangement.order.swapAt(from, to)
    }
  }
}
