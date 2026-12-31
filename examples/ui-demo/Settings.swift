import AppKit

extension Demo {
  func workspace() {
    let card = body.panel(\.section)
    let preview = body.panel(\.lower)
    preview.text("Preview", { $0.label(0) }, weight: .semibold)
    if page == .focus {
      focusControls(in: card)
      preview.segments(
        Layout.allCases.map(\.menuTitle), selected: Layout.allCases.firstIndex(of: desk.layout)!,
        name: "Window layout", in: { $0.controls(0) }, target: self,
        action: #selector(pickLayout(_:)))
    } else {
      layoutControls(in: card)
      let toggle = outlineSwitch(in: preview)
      let width = toggle.frame.width
      preview.text(
        "Focus outline",
        { grid in
          grid.controls(0).divided(atDistance: width + grid.spacing - 4, from: .maxXEdge).remainder
        }, align: .right)
    }
    if paused {
      for panel in [card, preview] {
        for case let control as NSControl in panel.subviews where !(control is NSTextField) {
          control.isEnabled = false
          if control is ActionButton { control.alphaValue = 0.4 }
        }
      }
    }
    let info = NSButton(
      image: NSImage(systemSymbolName: "info.circle", accessibilityDescription: nil)!,
      target: self, action: #selector(inspectWindow))
    info.isBordered = false
    info.contentTintColor = .secondaryLabelColor
    info.setAccessibilityLabel("Inspect focused sample window")
    info.toolTip = "Inspect Focused Window (⌘I)"
    inspectButton = preview.put(info) { grid in
      let row = grid.row(0)
      return Rect(x: row.minX + 54, y: row.midY - 12, width: 24, height: 24)
    }
    preview.put(desk, \.preview)
  }

  @discardableResult
  func outlineSwitch(in card: Canvas) -> NSSwitch {
    let toggle = NSSwitch()
    toggle.controlSize = .small
    toggle.sizeToFit()
    toggle.state = desk.highlight ? .on : .off
    toggle.setAccessibilityLabel("Focus outline")
    toggle.target = self
    toggle.action = #selector(toggleHighlight(_:))
    // Small switches are drawn four points inside their hit area.
    let size = toggle.frame.size
    card.put(toggle) { grid in
      let row = grid.row(0)
      return Rect(
        x: row.maxX - size.width + 4, y: (row.midY - size.height / 2).rounded(),
        width: size.width, height: size.height)
    }
    return toggle
  }

  func focusControls(in card: Canvas) {
    for i in 1..<4 { card.rule { $0.row(i) } }
    card.label("Focus outline", row: 0)
    outlineSwitch(in: card)
    card.label("Color", row: 1)
    let diameter: CGFloat = 20
    for (i, swatch) in Swatch.palette.enumerated() {
      let button = card.choice(
        swatch.name,
        { grid in
          let colors = grid.controls(1)
          let step = (colors.width - diameter) / CGFloat(Swatch.palette.count - 1)
          return Rect(
            x: colors.minX + (CGFloat(i) * step).rounded(),
            y: (colors.midY - diameter / 2).rounded(),
            width: diameter, height: diameter
          ).insetBy(dx: -5, dy: -5)
        },
        selected: desk.swatch.rgb == swatch.rgb,
        action: { [weak desk] in
          desk?.swatch = swatch
          desk?.redraw()
        },
        paint: { box, selected in
          let spot = box.insetBy(dx: 5, dy: 5)
          spot.fill(swatch.color, radius: diameter / 2)
          spot.outline(.black.withAlphaComponent(0.17), radius: diameter / 2, width: 0.75)
          if selected { symbol("checkmark", in: spot.insetBy(dx: 3.5, dy: 3.5), color: .black) }
        })
      button.toolTip = swatch.name
      button.isEnabled = desk.highlight
      button.alphaValue = desk.highlight ? 1 : 0.4
    }

    card.slider(
      "Line width", row: 2, value: desk.thickness, range: 0.5...12, step: 0.5,
      enabled: desk.highlight
    ) { [weak desk] value in
      desk?.thickness = value
      desk?.redraw()
    }
    card.slider(
      "Corner radius", row: 3, value: Double(desk.corner), range: 0...64,
      enabled: desk.highlight
    ) { [weak desk] value in
      desk?.corner = Int(value)
      desk?.redraw()
    }
  }

  func layoutControls(in card: Canvas) {
    for (i, mode) in Layout.allCases.enumerated() {
      _ = card.choice(
        mode.rawValue,
        { grid in
          let top = grid.row(0).union(grid.row(1))
          let step = (top.width + grid.spacing) / CGFloat(Layout.allCases.count)
          let x = top.minX + (CGFloat(i) * step).rounded()
          let right = top.minX + (CGFloat(i + 1) * step).rounded() - grid.spacing
          return Rect(x: x, y: 8, width: right - x, height: top.height - 12)
        }, selected: mode == desk.layout,
        action: { [weak desk, weak card] in
          desk?.layout = mode
          desk?.redraw()
          for case let picker as NSSegmentedControl in card?.subviews ?? [] {
            picker.isEnabled = mode == .scroll
          }
        }, paint: { box, selected in mode.drawChoice(in: box, selected: selected) })
    }
    card.rule { $0.row(2) }
    card.rule { $0.row(3) }
    let gap = card.slider("Window gap", row: 2, value: Double(desk.gap), range: 0...32) {
      [weak desk] value in
      desk?.gap = Int(value)
      desk?.redraw()
    }
    gap.onBeginDrag = { [weak desk] in desk?.simulation.beginGap() }
    gap.onEndDrag = { [weak desk] in desk?.simulation.endGap() }
    card.label("Scroll columns", row: 3)
    let columns = card.segments(
      ["1", "2", "3"], selected: desk.columns - 1,
      name: "Scroll columns", in: { $0.controls(3) }, target: self,
      action: #selector(setColumns(_:)))
    columns.isEnabled = desk.layout == .scroll
    columns.toolTip = "Choose Scroll to change the number of visible columns"
  }

  @objc func pickLayout(_ sender: NSSegmentedControl) {
    guard Layout.allCases.indices.contains(sender.selectedSegment) else { return }
    desk.layout = Layout.allCases[sender.selectedSegment]
    desk.redraw()
  }

  @objc func toggleHighlight(_ sender: NSSwitch) {
    desk.highlight = sender.state == .on
    if page == .focus {
      for case let control as NSControl in sender.superview?.subviews ?? [] {
        if control is SettingSlider || control is ActionButton {
          control.isEnabled = desk.highlight
        }
        if control is ActionButton { control.alphaValue = desk.highlight ? 1 : 0.4 }
      }
    }
    desk.redraw()
  }

  @objc func setColumns(_ sender: NSSegmentedControl) {
    guard (0..<sender.segmentCount).contains(sender.selectedSegment) else { return }
    desk.columns = sender.selectedSegment + 1
    desk.redraw()
  }

  func shortcuts() {
    let rows = [
      ("Show Finder", "⌥ F"), ("Previous app", "⌥ Q"), ("Stack windows", "⌥ ,"),
      ("Split windows", "⌥ /"), ("Focus left or right", "⌥ H   /   ⌥ L"),
      ("Focus down or up", "⌥ J   /   ⌥ K"), ("Toggle floating", "⌥ ⇧ Space"),
      ("Zoom window", "⌥ ⇧ F"), ("Balance splits", "⌥ ⇧ B"),
    ]
    let count = rows.count
    let card = body.panel { $0.shortcuts(count: count) }
    for (i, (name, keys)) in rows.enumerated() {
      let row: Placement = { $0.row(i, height: $0.shortcutHeight(count: count)) }
      if i > 0 { card.rule(row) }
      card.text(name, { row($0).divided(atDistance: 225, from: .minXEdge).slice })
      card.text(
        keys, { row($0).divided(atDistance: 160, from: .maxXEdge).slice },
        color: .secondaryLabelColor, align: .right)
    }
    body.text(
      "Starter shortcuts are shown for reference only.",
      { grid in
        grid.title.offsetBy(dx: 0, dy: grid.shortcuts(count: count).maxY)
      }, color: .secondaryLabelColor)
  }

  func onboarding() {
    let ready = scenario.canTile
    let isRex = scenario == .terminal
    let card = body.panel(\.section)
    for i in 1..<4 { card.rule { $0.row(i) } }
    func status(_ row: Int, _ label: String, _ value: String) {
      card.label(label, row: row)
      card.text(value, { $0.controls(row) }, color: .secondaryLabelColor, align: .right)
    }
    status(0, "Permission", ready ? "Granted" : scenario == .waiting ? "Waiting" : "Required")
    status(1, "Window controls", paused ? "Paused" : ready ? "Available" : "Off")
    let listener =
      scenario == .secure
      ? "Paused by Secure Input" : scenario == .listener ? "Unavailable" : "Active"
    status(2, "Keyboard shortcuts", paused ? "Paused" : ready ? listener : "Off")
    let actions = body.panel(\.setup)
    let title: Placement = { $0.row(0) }
    let left: Placement = { $0.action(primary: false) }
    let right: Placement = { $0.action(primary: true) }
    if !ready {
      let help = scenario == .missing
      let waiting = scenario == .waiting
      let setup = SSGAccessView(
        step: help ? .help : (waiting ? .waiting : .start),
        location: "~/.local/share/ssg/libexec/ssg.app",
        primary: { [weak self] in self?.show(waiting ? .ready : .waiting) },
        secondary: { [weak self] in
          guard let self else { return }
          show(help ? helpReturn : .missing)
        })
      actions.put(setup) { Rect(origin: .zero, size: $0.setup.size) }
      // The standalone prompt has a large icon and centered copy. The settings
      // pane already shows the icon and has its own margins and text styles.
      setup.icon.isHidden = true
      if waiting {
        setup.detail.stringValue =
          "In System Settings, open Privacy & Security → Accessibility and turn on SSG. You can simulate that step here."
      }
      setup.heading.font = .systemFont(ofSize: Grid.textSize, weight: .semibold)
      setup.detail.font = .systemFont(ofSize: Grid.textSize)
      setup.heading.alignment = .left
      setup.detail.alignment = .left
      actions.positionText(setup.heading, title)
      actions.positionText(setup.detail, \.message)
      if let path = setup.locationLabel {
        card.label("App location", row: 3)
        path.font = .systemFont(ofSize: Grid.textSize)
        path.textColor = .secondaryLabelColor
        path.alignment = .right
        card.put(path) { grid in
          grid.row(3).divided(atDistance: 260, from: .maxXEdge).slice.centered(height: 16).insetBy(
            dx: -2, dy: 0)
        }
      } else {
        status(3, "Requesting app", "SSG")
      }
      let secondary = setup.secondaryButton
      secondary.isBordered = true
      secondary.bezelStyle = .rounded
      secondary.title = help ? "Back to setup" : "Missing or duplicate?"
      let primary = setup.primaryButton
      primary.title =
        help ? "Preview in Settings" : waiting ? "Simulate access" : "Preview access request"
      primary.controlSize = .regular
      actions.position(primary, right)
      actions.position(secondary, left)
      for button in [secondary, primary] { button.font = .systemFont(ofSize: Grid.textSize) }
      return
    }
    status(3, "Permission owner", isRex ? "Rex" : "SSG")
    if paused {
      actions.text("Demo paused", title, weight: .semibold)
      actions.text(
        "The sample windows stay in place. Resume to use layout controls and the focus outline.",
        \.message,
        color: .secondaryLabelColor)
      let resume = actions.button("Resume", right) { [weak self] in self?.togglePause() }
      resume.keyEquivalent = "\r"
      return
    }
    let heading: String
    let summary: String
    let action: String
    switch scenario {
    case .ready:
      heading = "Ready to tile"
      summary =
        "Try arranging the sample windows. This demo leaves your Mac’s permissions and settings unchanged."
      action = "Try Split"
    case .terminal:
      heading = "Using Rex’s access"
      summary =
        "This session uses Rex’s permission. SSG needs its own access when it starts at login."
      action = "Preview login setup"
    case .secure:
      heading = "Secure Input is on"
      summary = "Shortcuts resume when you leave the password field or the app ends Secure Input."
      action = "Simulate leaving field"
    case .listener:
      heading = "Shortcuts are unavailable"
      summary = "SSG can still move windows. Retry the keyboard listener to restore shortcuts."
      action = "Simulate retry"
    case .start, .waiting, .missing: return
    }
    actions.text(heading, title, weight: .semibold)
    actions.text(summary, \.message, color: .secondaryLabelColor)
    actions.button(isRex ? "Show working service" : "Restart setup", left) { [weak self] in
      self?.show(isRex ? .ready : .start)
    }
    let primary = actions.button(action, right) { [weak self] in
      guard let self else { return }
      if scenario == .ready {
        desk.layout = .split
        navigate(.layout)
      } else {
        show(isRex ? .start : .ready)
      }
    }
    primary.keyEquivalent = "\r"
  }
}
