# Changelog

What changed in each release, for people who use ssg. The release workflow
publishes a version's section as its release notes.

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
