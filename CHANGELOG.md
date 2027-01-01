# Changelog

What changed in each release, for people who use ssg. The release workflow
publishes a version's section as its release notes.

## 0.3.0

SSG now gives agents and scripts a CLI for working with macOS windows
across displays.

**Breaking change.** The `ssg mcp` server has been removed. Remove its
entry from your agent configuration and run `ssg skill install` to choose
your agents, or `ssg skill install --all` for every supported target.
Scripts can use `ssg api list`, `ssg api describe NAME` and
`ssg api call NAME` to discover operations and exchange JSON.

- **Inspect.** `ssg space --json` shows window references, focus and
  display geometry without titles. When available, it also estimates
  window coverage and free space from the macOS window stack. A window
  belongs to the display it overlaps most, even on offset monitors.
- **Arrange.** `ssg tile` previews weighted grids and master-stack layouts
  across displays or within half a screen. It respects known window size
  limits. Use `ssg apply` to commit a plan.
- **Wait and verify.** `ssg wait` can wait for focus, visibility and
  placement together. `ssg verify` can check that a specific point is
  exposed before a click. Check the actual control in the app separately.
- **Restore.** Start with `ssg save review` and tag each step with
  `ssg apply --task review FILE`. Preview the result with
  `ssg restore review` and add `--apply` to restore confirmed changes.
  SSG skips windows that have since moved or been replaced.

## 0.2.3

Fixed a Stack bug that could leave a window at the laptop’s width on a
larger monitor. Windows now fit the destination display’s usable area
and gaps after a move or a change of primary display. Other windows keep
their manual snaps.

SSG now shows the correct app icon and Accessibility setup location when
started through a symbolic link.

## 0.2.2

Fixed a bug that could show a light SSG menu in Dark Mode. The menu now
follows your Mac’s appearance and keeps the menu bar icon selected while
it’s open.

The new header shows the SSG icon, version and status alongside the
display, layout and window count. It also reports paused shortcuts or
missing Accessibility access.

## 0.2.1

Removed the white outlines around focused windows and drag targets to
address lag when switching apps or moving windows. SSG no longer tracks
each mouse movement or calculates swap previews during a drag.

Drag to swap still works on release in Split and Scroll. Existing
`ssg.highlight(...)` calls and `drag_preview` settings have no effect
and can be removed from your Lua config.

## 0.2.0

SSG now has a menu bar icon. Open it to see the current display and layout,
pause window management, or find out why a window is floating. Your
existing Lua config stays in place.

- **Set up Accessibility.** SSG shows which app to allow and closes setup
  when access is granted. If macOS disconnects the keyboard listener, SSG
  retries automatically.
- **Control layouts from the menu.** Choose Stack, Split or the experimental
  Scroll layout, undo or redo an edit, and inspect the focused window.
  Use `ssg service start --no-menu` for keyboard and CLI control alone.
- **See where a window will land.** Drag a tile over another in Split or
  Scroll to preview a swap. Turn on **Focus Outline** in the menu, or add
  `ssg.highlight(true)` to your config for a persistent white outline.
- **Keep related windows together.** Group windows in a split, set rules
  for individual apps and dialogs, and choose layouts per display. SSG
  respects minimum window sizes and waits for Desktop changes to settle.
- **Pause without quitting.** `ssg pause` releases shortcuts and leaves
  windows in place. `ssg resume` accounts for windows opened and closed
  while paused.
- **Automate window changes.** Use `ssg explain focused`, filter windows,
  subscribe to changes, wait for focus and preview an arrangement before
  applying it. `ssg mcp` exposes these tools to MCP clients.
- **Recover usable space.** On macOS 27, SSG can restore tiled windows
  when a hidden Dock leaves space reserved after Mission Control.

If you previously ran a standalone development binary, macOS may ask
you to approve the signed SSG app once. The regular release keeps the
same bundle identifier and signing certificate as 0.1.1.

## 0.1.1

ssg spends less time processing window changes, running Lua shortcuts and
answering `ssg state`. Your existing config and key bindings work unchanged.

- **Faster event handling.** On an M4 Max, ssg processed events **2.46×**
  as fast with 36 windows and **12.53×** as fast with 400 windows.
  Across [eight benchmarks](https://github.com/phongndo/ssg#measuring-performance),
  the geometric mean speedup over 0.1.0 was **2.09×** in 24 paired runs.
  These timings exclude the socket and macOS Accessibility calls.
- **More reliable focus and resizing.** A reply about a different window
  can no longer complete a focus request or overwrite a window's saved frame.
- **Quicker installs.** The release installer now includes the archive's
  SHA-256 checksum, saving one download.

## 0.1.0

The first release. ssg is a fast, headless window manager for macOS that you
drive from the keyboard, the shell and Lua, with System Integrity Protection
left on.

- **App switching.** Summon an app by key, launching or reopening it if need
  be, and jump back to the one before.
- **Layouts.** `stack` fills the screen with each window; `bsp` tiles them.
  Each Desktop has its own, and dragging swaps or resizes tiles.
- **Lua config.** Keys run commands or functions, and hooks run when windows
  open, close, change or move. Editors complete and check the API.
- **A CLI and a JSON-RPC socket.** Everything a key can do, scripts and agents
  can do too, with `--json` output and stable error codes.
- **`ssg service`.** Runs ssg at login under launchd, writes a starter config if
  you have none, and keeps its Accessibility permission across updates.
