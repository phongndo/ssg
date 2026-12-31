import AppKit

extension Demo {
  @objc func inspectWindow() {
    if inspector.isShown {
      inspector.close()
      return
    }
    if page != .layout && page != .focus { navigate(.layout) }
    present()
    guard let anchor = inspectButton else { return }
    let sample = desk.simulation
    let app = sample.selected
    let controller = NSViewController()
    let details = Canvas(frame: Rect(x: 0, y: 0, width: 300, height: 168))
    controller.view = details
    func row(_ top: CGFloat, _ height: CGFloat) -> Placement {
      { _ in Rect(x: 16, y: top, width: 268, height: height) }
    }
    details.text("\(app.rawValue) · \(app.title)", row(12, 20), weight: .semibold)
    details.text(
      "\(Simulation.display) · \(sample.placement)", row(34, 18), color: .secondaryLabelColor)
    details.text(sample.explanation, row(58, 52))
    let floating = sample.current.floating.contains(app)
    let button = details.button(floating ? "Return to Layout" : "Float Window", row(120, 32)) {
      [weak self] in
      guard let self, !paused, desk.simulation.selected == app else { return }
      inspector.close()
      desk.simulation.toggleFloating()
      desk.redraw()
    }
    button.isEnabled = !paused
    details.arrange(Grid(root.bounds.size))
    inspector.behavior = .transient
    inspector.contentViewController = controller
    inspector.show(relativeTo: anchor.bounds, of: anchor, preferredEdge: .maxY)
  }
}
