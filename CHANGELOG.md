# Changelog

What changed in each release, for people who use ssg. The release workflow
publishes a version's section as its release notes.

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
