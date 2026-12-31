// Standalone AppKit concept. All permissions, windows and shortcuts are examples.
// No Accessibility calls, global event taps, daemon connection or config writes.
import AppKit

enum Page: String, CaseIterable {
  case access = "Accessibility"
  case layout = "Layout"
  case focus = "Focus"
  case keys = "Shortcuts"
  var tint: NSColor {
    switch self {
    case .access: NSColor(rgb: 0x2585F8)
    case .layout: NSColor(rgb: 0xF79221)
    case .focus: NSColor(rgb: 0xF55440)
    case .keys: NSColor(rgb: 0x75777F)
    }
  }
  var keywords: String {
    switch self {
    case .access: "permission privacy security grant duplicate setup listener secure input rex"
    case .layout:
      "stack split bsp scroll columns gap spacing windows tiling inspect inspector floating display swap undo redo"
    case .focus: "outline color highlight line width border corner radius"
    case .keys: "key bindings hotkeys finder previous app left right up down floating zoom balance"
    }
  }
  var icon: String {
    switch self {
    case .access: "accessibility"
    case .layout: "rectangle.split.2x1"
    case .focus: "viewfinder"
    case .keys: "keyboard"
    }
  }
}

enum Scenario: String, CaseIterable {
  case start = "First launch"
  case waiting = "Waiting for access"
  case missing = "Missing or duplicate"
  case ready = "Access granted"
  case terminal = "Running from Rex"
  case secure = "Secure Input"
  case listener = "Listener stopped"

  var status: String {
    switch self {
    case .start, .missing: "Setup needed"
    case .waiting: "Waiting"
    case .ready: "Running"
    case .terminal: "Using Rex"
    case .secure: "Secure Input"
    case .listener: "Shortcuts off"
    }
  }
  var canTile: Bool { self != .start && self != .waiting && self != .missing }

  var menuNotice: String? {
    switch self {
    case .ready: nil
    case .start, .waiting, .missing: "Finish Setup…"
    case .secure: "Secure Input Is On…"
    case .listener: "Shortcuts Unavailable…"
    case .terminal: "Using Rex’s Access…"
    }
  }
}

@MainActor
final class Demo: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuDelegate,
  NSSearchFieldDelegate,
  NSMenuItemValidation
{
  var window: NSWindow!
  var status: NSStatusItem!
  private lazy var activeIcon = SSGMenuImage(false)
  private lazy var pausedIcon = SSGMenuImage(true)
  let root = Canvas()
  let side = Canvas(), body = Canvas(), navigation = Canvas(), desk = Desktop()
  let search = NSSearchField()
  let inspector = NSPopover()
  weak var inspectButton: NSButton?
  var paused: Bool { desk.simulation.paused }
  var statusText: String { paused ? "Paused" : scenario.status }
  let identity = ActionButton(title: "SSG Demo", target: nil, action: nil)
  var page = Page.access
  var scenario = Scenario.start
  var helpReturn = Scenario.start
  var previous: [Page] = [], next: [Page] = []

  func applicationDidFinishLaunching(_ notification: Notification) {
    let frame = Rect(origin: .zero, size: Grid.initial)
    window = NSWindow(
      contentRect: frame,
      styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
      backing: .buffered, defer: false)
    window.title = "SSG Demo"
    window.titlebarAppearsTransparent = true
    window.toolbarStyle = .unifiedCompact
    let bar = NSToolbar(identifier: "Settings")
    bar.showsBaselineSeparator = false
    window.toolbar = bar
    window.titleVisibility = .hidden
    window.isReleasedWhenClosed = false
    window.isMovableByWindowBackground = true
    window.setAccessibilitySubrole(.dialog)
    window.contentMinSize = Grid.minimum
    window.delegate = self
    root.fill = .surface(dark: 0x090909, light: 0xF5F5F7)
    window.contentView = root
    root.put(side, \.side)
    side.fill = .surface(dark: 0x0F0F10, light: 0xEBEBED)
    root.put(Canvas(), \.divider).fill = .labelColor.withAlphaComponent(0.09)
    root.put(body, \.body)
    setUpMenus()
    setUpSidebar()
    if CommandLine.arguments.contains("--preview-highlight") {
      scenario = .ready
      page = .focus
      desk.simulation = Simulation(layout: .split)
      desk.highlight = true
    }
    render()
    window.center()
    window.setFrameAutosaveName("SSG Demo Settings")
    present()
    window.makeFirstResponder(nil)
  }

  func windowDidResignKey(_ notification: Notification) { desk.cancelDrag() }

  func windowDidResize(_ notification: Notification) {
    root.arrange(Grid(root.bounds.size))
  }

  func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows: Bool) -> Bool {
    present()
    return true
  }

  @objc func present() {
    if window.isMiniaturized { window.deminiaturize(nil) }
    window.makeKeyAndOrderFront(nil)
    NSApp.activate()
  }

  func setUpMenus() {
    let main = NSMenu()
    let app = NSMenu(title: "SSG Demo")
    main.addItem(withTitle: "SSG Demo", action: nil, keyEquivalent: "").submenu = app
    app.addItem(
      withTitle: "About SSG Demo",
      action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
    app.addItem(withTitle: "Settings…", action: #selector(settings), keyEquivalent: ",").target =
      self
    app.addItem(withTitle: "Reset Demo", action: #selector(reset), keyEquivalent: "").target = self
    app.addItem(
      withTitle: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
    app.addItem(.separator())
    app.addItem(
      withTitle: "Quit SSG Demo", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q"
    )
    let edit = NSMenu(title: "Edit")
    main.addItem(withTitle: "Edit", action: nil, keyEquivalent: "").submenu = edit
    edit.addItem(withTitle: "Undo Layout Change", action: #selector(undoLayout), keyEquivalent: "z")
      .target = self
    let redo = edit.addItem(
      withTitle: "Redo Layout Change", action: #selector(redoLayout), keyEquivalent: "z")
    redo.keyEquivalentModifierMask = [.command, .shift]
    redo.target = self
    edit.addItem(.separator())
    for (name, action, key) in [
      ("Cut", #selector(NSText.cut(_:)), "x"), ("Copy", #selector(NSText.copy(_:)), "c"),
      ("Paste", #selector(NSText.paste(_:)), "v"),
      ("Select All", #selector(NSText.selectAll(_:)), "a"),
    ] {
      edit.addItem(withTitle: name, action: action, keyEquivalent: key)
    }
    edit.addItem(.separator())
    edit.addItem(withTitle: "Find Setting…", action: #selector(findSetting), keyEquivalent: "f")
      .target = self
    let view = NSMenu(title: "View")
    main.addItem(withTitle: "View", action: nil, keyEquivalent: "").submenu = view
    view.addItem(withTitle: "Back", action: #selector(back), keyEquivalent: "[").target = self
    view.addItem(withTitle: "Forward", action: #selector(forward), keyEquivalent: "]").target = self
    view.addItem(.separator())
    view.addItem(
      withTitle: "Inspect Focused Window…", action: #selector(inspectWindow), keyEquivalent: "i"
    ).target = self
    NSApp.mainMenu = main
    status = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
    let menu = NSMenu()
    menu.delegate = self
    menu.autoenablesItems = false
    status.menu = menu
  }

  func menuNeedsUpdate(_ menu: NSMenu) {
    menu.removeAllItems()
    @discardableResult
    func add(_ title: String, _ symbol: String, _ action: Selector?, key: String = "") -> NSMenuItem
    {
      let item = menu.addItem(withTitle: title, action: action, keyEquivalent: key)
      item.target = self
      SSGMenuSymbol(item, symbol)
      return item
    }
    if let notice = scenario.menuNotice {
      add(
        notice, scenario.canTile ? "exclamationmark.circle" : "accessibility", #selector(showAccess)
      )
      menu.addItem(.separator())
    }
    if scenario.canTile {
      if paused { menu.addItem(.sectionHeader(title: "SSG Demo paused")) }
      menu.addItem(.sectionHeader(title: desk.simulation.summary))
      add(
        paused ? "Resume SSG Demo" : "Pause SSG Demo", paused ? "play" : "pause",
        #selector(togglePause))
      add("Inspect Focused Window…", "scope", #selector(inspectWindow))
      menu.addItem(.separator())
      let choices = NSMenu(title: "Layout")
      choices.autoenablesItems = false
      let layouts = add("Layout", "rectangle.split.2x1", nil)
      layouts.submenu = choices
      layouts.isEnabled = !paused
      for layout in Layout.allCases {
        let item = choices.addItem(
          withTitle: layout == .split ? "Split (BSP)" : layout.menuTitle,
          action: #selector(chooseLayout(_:)), keyEquivalent: "")
        item.target = self
        item.representedObject = layout
        item.isEnabled = !paused
        item.state = desk.layout == layout ? .on : .off
      }
      add("Undo Layout Change", "arrow.uturn.backward", #selector(undoFromMenu)).isEnabled =
        desk.simulation.canUndo
      add("Redo Layout Change", "arrow.uturn.forward", #selector(redoFromMenu)).isEnabled =
        desk.simulation.canRedo
      let outline = add("Focus Outline", "viewfinder", #selector(toggleOutline))
      outline.state = desk.highlight ? .on : .off
      outline.isEnabled = !paused
      menu.addItem(.separator())
    }
    add("Settings…", "gearshape", #selector(settings), key: ",")
    add("Quit SSG Demo", "power", #selector(NSApplication.terminate(_:)), key: "q").target = NSApp
  }

  func setUpSidebar() {
    search.placeholderString = "Search Settings"
    search.setAccessibilityLabel("Search settings")
    search.delegate = self
    search.font = .systemFont(ofSize: Grid.textSize)
    side.put(search) { $0.search.centered(height: 26) }
    side.put(identity, \.profile)
    identity.onClick = { [weak self] in self?.chooseScenario() }
    identity.target = identity
    identity.action = #selector(ActionButton.clicked)
    identity.toolTip = "Demo scenarios and reset"
    side.put(navigation, \.links)
    let copy = side.button("Copy Lua", \.copy) {}
    copy.image = NSImage(
      systemSymbolName: "chevron.left.forwardslash.chevron.right", accessibilityDescription: nil)
    copy.imagePosition = .imageLeading
    copy.imageHugsTitle = true
    copy.toolTip = "Copy the preview’s layout and focus settings as Lua"
    copy.onClick = { [weak self, weak copy] in
      guard let self, let copy else { return }
      let pasteboard = NSPasteboard.general
      pasteboard.clearContents()
      copy.title = pasteboard.setString(desk.lua, forType: .string) ? "Copied" : "Copy failed"
      DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak copy] in
        copy?.title = "Copy Lua"
      }
    }
  }

  var matches: [Page] {
    let words = search.stringValue.split(whereSeparator: \.isWhitespace)
    return Page.allCases.filter { item in
      words.allSatisfy {
        (item.rawValue + " " + item.keywords).localizedCaseInsensitiveContains(String($0))
      }
    }
  }

  func drawNavigation() {
    navigation.clear()
    let results = matches
    if results.isEmpty {
      navigation.text(
        "No settings found", { $0.link(0) }, color: .secondaryLabelColor, align: .center)
    }
    for (i, dest) in results.enumerated() {
      let selected = page == dest
      let button = navigation.button(
        dest.rawValue, { $0.link(i) },
        { [weak self] in
          self?.navigate(dest)
        })
      button.setAccessibilityValue(selected ? "Selected" : "")
      button.paint = { box in
        if selected { box.fill(.labelColor.withAlphaComponent(0.085), radius: 8) }
        let badge = Rect(x: 8, y: box.midY - 10, width: 20, height: 20)
        badge.fill(dest.tint, radius: 5)
        symbol(dest.icon, in: badge.insetBy(dx: 3, dy: 3))
        caption(
          dest.rawValue, in: box.offsetBy(dx: 40, dy: 0), weight: selected ? .semibold : .regular)
      }
    }
    navigation.arrange(Grid(root.bounds.size))
  }

  @objc func findSetting() {
    present()
    window.makeFirstResponder(search)
    search.selectText(nil)
  }

  func controlTextDidChange(_ obj: Notification) { drawNavigation() }
  func control(_ control: NSControl, textView: NSTextView, doCommandBy command: Selector) -> Bool {
    guard control === search else { return false }
    switch command {
    case #selector(NSResponder.insertNewline(_:)):
      guard let match = matches.first, !search.stringValue.isEmpty else { return true }
      navigate(match)
    case #selector(NSResponder.cancelOperation(_:)):
      window.makeFirstResponder(nil)
      search.stringValue = ""
      drawNavigation()
    default: return false
    }
    return true
  }

  func navigate(_ target: Page) {
    if page != target {
      previous.append(page)
      next.removeAll()
      page = target
    }
    render()
  }

  @objc func back() {
    guard let target = previous.popLast() else { return }
    next.append(page)
    page = target
    render()
  }

  @objc func forward() {
    guard let target = next.popLast() else { return }
    previous.append(page)
    page = target
    render()
  }

  func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
    let typing = window?.firstResponder as? NSTextView
    switch menuItem.action {
    case #selector(back): return !previous.isEmpty
    case #selector(forward): return !next.isEmpty
    case #selector(undoLayout):
      menuItem.title = typing == nil ? "Undo Layout Change" : "Undo Typing"
      if let typing { return typing.undoManager?.canUndo == true }
      return desk.simulation.canUndo
    case #selector(redoLayout):
      menuItem.title = typing == nil ? "Redo Layout Change" : "Redo Typing"
      if let typing { return typing.undoManager?.canRedo == true }
      return desk.simulation.canRedo
    default: return true
    }
  }

  @objc func undoLayout() {
    if let editor = window.firstResponder as? NSTextView {
      editor.undoManager?.undo()
      return
    }
    undoFromMenu()
  }

  @objc func undoFromMenu() {
    guard desk.simulation.canUndo else { return }
    desk.simulation.undo()
    updatePreview(.layout)
  }

  @objc func redoLayout() {
    if let editor = window.firstResponder as? NSTextView {
      editor.undoManager?.redo()
      return
    }
    redoFromMenu()
  }

  @objc func redoFromMenu() {
    guard desk.simulation.canRedo else { return }
    desk.simulation.redo()
    updatePreview(.layout)
  }

  @objc func togglePause() {
    guard scenario.canTile else { return }
    desk.simulation.paused.toggle()
    render()
  }

  func updateIdentity() {
    let state = statusText
    let running = scenario == .ready && !paused
    identity.setAccessibilityLabel("SSG Demo, \(state). Choose a demo scenario")
    identity.paint = { box in
      let icon = Rect(x: 0, y: box.midY - 18, width: 36, height: 36)
      NSApp.applicationIconImage.draw(
        in: icon, from: .zero, operation: .sourceOver,
        fraction: 1, respectFlipped: true, hints: nil)
      let badge = Rect(x: icon.maxX - 11, y: icon.maxY - 11, width: 10, height: 10)
      badge.fill(running ? .systemGreen : .systemOrange, radius: 5)
      badge.outline(.surface(dark: 0x0F0F10, light: 0xEBEBED), radius: 5, width: 1.5)
      let text = box.offsetBy(dx: 40, dy: 0)
      caption("SSG Demo", in: text.offsetBy(dx: 0, dy: -9), weight: .semibold)
      caption(state, in: text.offsetBy(dx: 0, dy: 9), color: .secondaryLabelColor)
      symbol(
        "chevron.down", in: Rect(x: box.maxX - 19, y: box.midY - 6, width: 12, height: 12),
        color: .secondaryLabelColor)
    }
  }

  func chooseScenario() {
    let menu = NSMenu()
    menu.addItem(.sectionHeader(title: "Demo Scenario"))
    for state in Scenario.allCases {
      let item = NSMenuItem(
        title: state.rawValue, action: #selector(scenarioChanged(_:)), keyEquivalent: "")
      item.target = self
      item.representedObject = state
      item.state = state == scenario ? .on : .off
      menu.addItem(item)
    }
    menu.addItem(.separator())
    menu.addItem(withTitle: "Reset Demo", action: #selector(reset), keyEquivalent: "").target = self
    menu.popUp(positioning: nil, at: NSPoint(x: 0, y: identity.bounds.maxY), in: identity)
  }

  // Menu bar actions never bring the demo to the front.
  func updatePreview(_ preferred: Page) {
    if window.isVisible && page != .layout && page != .focus {
      navigate(preferred)
    } else {
      render()
    }
  }

  @objc func chooseLayout(_ sender: NSMenuItem) {
    guard scenario.canTile, !paused, let layout = sender.representedObject as? Layout else {
      return
    }
    desk.layout = layout
    updatePreview(.layout)
  }

  @objc func toggleOutline() {
    guard scenario.canTile, !paused else { return }
    desk.highlight.toggle()
    updatePreview(.focus)
  }

  @objc func showAccess() {
    navigate(.access)
    present()
  }

  @objc func settings() {
    if page == .access && scenario.canTile { navigate(.layout) }
    present()
  }

  @objc func reset() {
    scenario = .start
    helpReturn = .start
    desk.simulation = Simulation()
    desk.highlight = false
    desk.thickness = 2
    desk.corner = 12
    desk.swatch = Swatch.palette[0]
    page = .access
    previous.removeAll()
    next.removeAll()
    showAccess()
  }

  func render() {
    inspector.close()
    desk.cancelDrag()
    window.makeFirstResponder(nil)
    search.stringValue = ""
    updateIdentity()
    drawNavigation()
    status.button?.image = paused ? pausedIcon : activeIcon
    status.button?.toolTip = "SSG Demo · " + statusText
    status.button?.setAccessibilityLabel("SSG Demo, " + statusText)
    body.clear()
    body.text(page.rawValue, \.title, size: Grid.titleSize, weight: .semibold)
    switch page {
    case .access: onboarding()
    case .focus, .layout: workspace()
    case .keys: shortcuts()
    }
    root.arrange(Grid(root.bounds.size))
    if page == .layout || page == .focus { desk.redraw() }
    window.recalculateKeyViewLoop()
  }

  @objc func scenarioChanged(_ sender: NSMenuItem) {
    if let state = sender.representedObject as? Scenario { show(state) }
  }

  func show(_ state: Scenario) {
    if state == .missing && scenario != .missing {
      helpReturn = scenario == .waiting ? .waiting : .start
    }
    scenario = state
    if !state.canTile { desk.simulation.paused = false }
    navigate(.access)
  }
}

let app = NSApplication.shared
let delegate = Demo()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
