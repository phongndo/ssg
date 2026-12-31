// Run with examples/ui-demo/build.sh --test. Native controls stay offscreen.
// No Accessibility calls, global shortcuts, daemon or live desktop changes.
import AppKit

let bounds = CGRect(x: 0, y: 0, width: 408, height: 90)

extension CGRect {
  var center: CGPoint { CGPoint(x: midX, y: midY) }
}

func testHistory() {
  var demo = Simulation()
  let initial = demo.current
  precondition(!demo.canUndo && !demo.canRedo)
  demo.edit { $0.layout = .stack }
  precondition(!demo.canUndo)
  demo.edit { $0.layout = .split }
  let split = demo.current
  demo.beginGap()
  for value in 11...32 { demo.edit { $0.gap = value } }
  demo.endGap()
  demo.undo()
  precondition(demo.current == split)
  demo.undo()
  precondition(demo.current == initial && !demo.canUndo)
  demo.redo()
  demo.redo()
  precondition(demo.current.gap == 32 && demo.current.layout == .split)
  demo.undo()
  demo.selected = .notes
  precondition(demo.canRedo)
  demo.toggleFloating()
  precondition(!demo.canRedo && demo.placement == "Floating")
  demo.undo()
  precondition(demo.current == split && demo.selected == .notes)
  demo.redo()
  precondition(demo.current.managed == [.finder, .safari])
  for i in 0..<40 { demo.edit { $0.gap = i % 2 } }
  for _ in 0..<32 { demo.undo() }
  precondition(!demo.canUndo && demo.canRedo)
}

func testPolicyAndPause() {
  var demo = Simulation(layout: .split)
  precondition(SampleRule.first(for: .finder, title: "Downloads") == 0)
  precondition(SampleRule.first(for: .finder, title: "Documents") == 1)
  precondition(!SampleRule.rules[1].tiles)
  precondition(SampleRule.first(for: .safari, title: "Downloads") == nil)
  precondition(demo.summary == "Demo Display · Split · 3 managed")
  demo.toggleFloating()
  precondition(demo.current.managed == [.notes, .safari])
  precondition(demo.summary == "Demo Display · Split · 2 managed")
  let floating = demo.current
  demo.paused = true
  demo.undo()
  demo.toggleFloating()
  demo.edit { $0.layout = .scroll }
  demo.drop(.notes, at: CGPoint(x: 320, y: 50), in: bounds)
  precondition(!demo.canUndo && !demo.canRedo && demo.current == floating)
  demo.paused = false
  demo.undo()
  precondition(demo.current.managed.count == 3)
}

func testFrames() -> Int {
  var checked = 0
  for box in [
    bounds, CGRect(x: 0, y: 0, width: 496, height: 166),
    CGRect(x: 0, y: 0, width: 840, height: 684),
  ] {
    for layout in Layout.allCases {
      for columns in 1...3 {
        for gap in [0, 32] {
          for mask in 0..<8 {
            var sample = Simulation(layout: layout)
            sample.edit {
              $0.gap = gap
              $0.columns = columns
            }
            for (i, app) in SampleWindow.allCases.enumerated() where mask & (1 << i) != 0 {
              sample.selected = app
              sample.toggleFloating()
            }
            for app in SampleWindow.allCases {
              sample.selected = app
              let frames = sample.current.geometry(in: box, selected: app)
              precondition(Set(frames.map { $0.0 }).count == frames.count)
              precondition(frames.contains { $0.0 == app })
              for (target, rect) in frames {
                precondition(box.contains(rect) && rect.width > 0 && rect.height > 0)
                guard let match = sample.swapTarget(from: app, at: rect.center, in: box) else {
                  continue
                }
                precondition(match == target && match != app && layout != .stack)
                var copy = sample
                copy.drop(app, at: rect.center, in: box)
                let after = copy.current.geometry(in: box, selected: app)
                precondition(after.first { $0.0 == app }?.1 == rect)
                copy.undo()
                precondition(copy.current == sample.current)
                copy.redo()
                precondition(copy.current.order != sample.current.order)
              }
              precondition(sample.swapTarget(from: app, at: .zero, in: box) == nil)
              checked += 1
            }
          }
        }
      }
    }
  }
  return checked
}

@MainActor
func testMenuHeader() {
  let summary = "Built-in Retina Display  ·  Stack  ·  4 windows"
  let long = String(repeating: "Long display name ", count: 15) + " · Split · 128 windows"
  for style: NSAppearance.Name in [.aqua, .darkAqua] {
    for (desktop, notice) in [
      (summary, ""), (summary, "Paused"), ("", "Accessibility required"),
      (long, "Secure Input is blocking shortcuts"),
    ] {
      let item = SSGMenuHeader("SSG", "1.2.3", desktop, notice)
      guard let row = item.view else { preconditionFailure("Missing status header") }
      row.appearance = NSAppearance(named: style)
      let state = notice.isEmpty ? "Running" : notice
      let label = "SSG 1.2.3, \(state)" + (desktop.isEmpty ? "" : ", \(desktop)")
      precondition(!item.isEnabled && item.action == nil)
      precondition(row.accessibilityLabel() == label)
      precondition(row.autoresizingMask.contains(.width))
      precondition(row.frame.width <= 380)
      for extra in [0.0, 47.0] {
        row.setFrameSize(NSSize(width: row.frame.width + extra, height: row.frame.height))
        row.layoutSubtreeIfNeeded()
        let labels = row.subviews.compactMap { $0 as? NSTextField }
        for value in ["SSG", "1.2.3", state, desktop] where !value.isEmpty {
          guard let field = labels.first(where: { $0.stringValue == value }) else {
            preconditionFailure("Missing header field")
          }
          precondition(row.bounds.contains(field.frame))
          if value != long { precondition(field.frame.width + 1 >= field.fittingSize.width) }
          for other in labels where other !== field && !other.stringValue.isEmpty {
            precondition(!field.frame.intersects(other.frame))
          }
        }
      }
    }
  }
}

@MainActor
func testNativeViews() {
  NSApplication.shared.setActivationPolicy(.prohibited)
  testMenuHeader()
  // Compare rendered pixels. The system icon can have different sets of
  // cached sizes on consecutive requests.
  func pixels(_ image: NSImage?) -> Data? {
    image?.cgImage(forProposedRect: nil, context: nil, hints: nil)?.dataProvider?.data as Data?
  }
  let app = NSRunningApplication.current
  guard app.bundleURL?.lastPathComponent == "SSG Demo.app",
    let artwork = pixels(app.icon)
  else { preconditionFailure("Missing linked app bundle or icon") }
  let header = SSGMenuHeader("SSG", "1.2.3", "", "")
  let images = header.view?.subviews.compactMap { ($0 as? NSImageView)?.image }
  precondition(images?.contains { pixels($0) == artwork } == true, "Wrong menu icon")
  let path =
    "~/Library/Application Support/" + String(repeating: "Long name/", count: 8) + "ssg.app"
  for step: SSGAccessStep in [.start, .waiting, .help] {
    var actions = 0
    let view = SSGAccessView(
      step: step, location: path, primary: { actions += 1 },
      secondary: { actions += 2 })
    precondition(pixels(view.icon.image) == artwork, "Wrong setup icon")
    view.primaryButton.performClick(nil)
    view.secondaryButton.performClick(nil)
    precondition(actions == 3)
    if step != .help {
      precondition(view.locationLabel == nil)
      continue
    }
    guard let field = view.locationLabel else { preconditionFailure("Missing app location") }
    precondition(field.isSelectable && field.toolTip == path)
    precondition(!view.detail.frame.intersects(field.frame))
    // hitTest takes superview coordinates. This detached root is flipped.
    let center = CGPoint(x: field.frame.midX, y: view.bounds.height - field.frame.midY)
    precondition(view.hitTest(center) === field)
  }
  let running = SSGMenuImage(false)
  let paused = SSGMenuImage(true)
  precondition(running.isTemplate && paused.isTemplate && running.size == paused.size)
  precondition(running.tiffRepresentation != paused.tiffRepresentation)
}

testNativeViews()
testHistory()
testPolicyAndPause()
print("Native views, demo history, policy, pause and \(testFrames()) layout cases passed.")
