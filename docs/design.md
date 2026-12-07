# ssg design

ssg is a headless window manager for macOS, for people who drive their Mac
from the keyboard and from scripts. It aims to be fast, small, and to feel like
part of macOS. This document records the decisions behind it and the shape of
the code. [research/prior-art.md](research/prior-art.md) holds the evidence
from other window managers.

## Decisions

- **SIP stays on.** ssg uses only what works with System Integrity Protection
  enabled: public APIs, the Accessibility API, and a few SkyLight calls that
  need no scripting addition. Every private call is looked up at run time and
  reported by `ssg doctor`, so a macOS release that removes one degrades a
  feature instead of breaking ssg.
- **macOS owns Spaces.** ssg does not create, switch or move windows between
  Spaces; the system shortcuts ("Switch to Desktop N") do that. yabai 7.1.19+
  shows SIP-on Space control is possible through synthesized gestures and
  bridged SkyLight calls, but it is undocumented and has open bugs, so ssg
  leaves it out. If it is ever added, it will be an optional capability that
  doctor reports.
- **Headless.** No menu bar item, windows or settings UI. Configuration is a
  Lua file. Control is a CLI and a JSON-RPC socket that scripts and agents use
  as readily as people do.
- **One native binary.** C++23. The only Objective-C++ is
  `src/platform/workspace.mm`, for NSWorkspace; everything else uses C APIs
  (CoreGraphics, Accessibility, CoreFoundation, libdispatch).
- **Layers, not workspaces (planned).** Within a Space, windows will be grouped
  into layers, each a full-screen arrangement with its own layout, so Notion and
  Calendar can tile on one layer while other apps stack on another. Switching
  layers only raises windows and never resizes them.

## Architecture

```
          ┌──────────────┐   KeyDown    ┌───────────────────────────┐
key ────▶ │ event tap    │ ───────────▶ │ main thread               │
          │ (own thread) │              │                           │
          └──────────────┘              │  state ─▶ reduce(event)   │
          ┌──────────────┐   Request    │        ◀─ state, effects  │
socket ─▶ │ IPC server   │ ───────────▶ │                           │
          │ (own thread) │ ◀─── Reply ─ │  perform each effect      │
          └──────────────┘              └─────────────┬─────────────┘
          NSWorkspace notifications ─────────────────▶│ Activate, ForceFront,
          (launched, terminated, activated)           │ Launch, StartDeadline,
                                                      ▼ LoadConfig, Reply, Log
```

- **The core is pure** (`src/core/`). `reduce(state, event)` returns a new state and
  a list of effects: data that says what to do, not code that does it. It reads
  no clock, since every event carries its time, and touches no macOS API. It
  builds and tests on Linux.
- **The daemon performs effects** (`src/daemon/daemon.cpp`). The results come back as
  events, so every decision stays in the reducer and can be tested.
- **Timeouts are deadlines.** A step that may not finish starts a deadline; a
  `DeadlineFired` event resolves it. ssg never polls. Idle, it does no work at
  all.
- **The key path does no work.** The tap thread checks a key against the bound
  chords, swallows it if bound, and queues a `KeyDown`. Lua, JSON and IPC never
  run on it. If macOS disables the tap as slow, ssg re-enables it and logs that.
- **IPC parses off the main thread.** The socket thread reads and parses
  requests and answers malformed ones itself. It drops a client that stops
  reading.
- **Limits.** The socket thread drops a client with a line over 1 MiB or more
  than 4 MiB of unread replies. It serves 256 clients at once and turns away
  the rest, and it serves only the user who owns it. At most 1024 `wait.front`
  requests can wait at once; more are refused as `busy`.
- **Lua runs on its own queue, never on the main thread.** The config's Lua
  state lives on one serial queue for as long as that config is loaded, so a
  slow config or key function never delays a key or a reply. A config loads
  whole or not at all: a Lua error names the file and line and keeps the config
  that last loaded, functions included. Lua that runs too long (a second for a
  config, 200 ms for a key's function) is stopped; a blocking call such as
  `os.execute` is not. `require` loads Lua files only: ssg is built without
  `dlopen`, so no native code enters the daemon.
- **Primitives over features.** ssg provides small pieces and Lua composes
  them. A key binds to a command or to a Lua function; a function reads
  `ssg.front()` and `ssg.apps()`, a snapshot taken when the key was pressed,
  and acts with `ssg.summon()`. Marks, for example, are a few lines of Lua in
  [examples/init.lua](../examples/init.lua), not a feature of the daemon. The
  core sees a function only as a handle, `LuaFunction{generation, index}`: a
  bound key emits `CallLua`, and the commands the function issues come back as
  `ScriptCommand` events, run like a key's. A handle from a replaced config
  does nothing.

### Windows

ssg follows the windows of every regular app through the Accessibility API.
Measured on macOS 27 (M-series, December 2026):

| Call | Cost |
|---|---|
| Window number (`_AXUIElementGetWindow`) | 0.05 ms |
| Read one window's frame | 0.15–0.4 ms |
| List an app's windows | 4–31 ms |
| Move a window | ~1 ms |
| Resize a window | 4–47 ms (Terminal 4–8, TextEdit 6–12, Finder 16–47) |

- **Each app has its own queue.** An Accessibility call blocks until the app
  answers, so every call for an app runs on that app's serial queue, with a
  one-second timeout. A hung app delays only itself; the main thread makes no
  Accessibility calls. Shutdown waits half a second for the queues, then
  leaves a hung one behind.
- **A cache kept by notifications.** Observers on each app and window run on
  the main run loop and only queue work. A move, resize or retitle reads that
  one window; at most one read per window and one listing per app wait at a
  time, so a drag costs a read or two. Opening or closing a window lists the
  app again, as does a Space change. Lua and `ssg state` read the cache and
  never query macOS.
- **Windows are plain data in the core.** `WindowsListed` replaces an app's
  windows, `WindowUpdated` one window, `WindowFocused` an app's focused window.
  Events can arrive after the window closed or the app quit; the reducer
  ignores what it does not know. A window id belongs to one app.
- **One coordinate system:** points, origin at the top left of the main
  display, y down, as the Accessibility API reports windows. AppKit's screens
  are converted at the boundary (`from_appkit` in `src/core/geometry.hpp`).
- **What ssg sees.** Windows with the role `AXWindow` and a window number.
  The Accessibility API is said to report only windows on the Spaces on
  screen; that is not yet verified (tested on one Space). `standard` marks
  ordinary windows, so layouts can skip
  dialogs and panels. A window closed to the background (Spotify's, after
  Cmd-W) is not offered by the Accessibility API, so ssg does not list it.
- **Setting frames (next).** Apps round sizes: Terminal snaps to its character
  grid, so a request for 700 x 500 lands at 699 x 499. A frame command will
  skip a frame the window already has, accept whatever frame the app settles
  on, and never retry. Resizes cost far more than moves, so a layout moves
  only the windows whose frames change, each app on its own queue.

### Summon

Summon brings an app to the front, as Cmd-Tab does, or launches it.

```
            ┌── already in front ──▶ reply "none"
summon ─────┼── running ──▶ Activating ──(150 ms)──▶ Forcing ──(500 ms)──▶ fail
            └── not running ──▶ Launching ──(10 s)──▶ fail
                       any phase ──(the app becomes active)──▶ reply with latency
```

- `Activating` uses the public activation call, which on macOS 14 and later an
  app may decline. If the app is not active after 150 ms, `Forcing` uses
  SkyLight's `_SLPSSetFrontProcessWithOptions`, the call yabai uses with SIP on.
- A newer summon replaces one in flight: pressing two app keys quickly ends on
  the second app.
- The reply's `via` field says which path worked. `ssg bench` collects those
  fields.

## Protocol

Newline-delimited JSON-RPC 2.0 on `~/Library/Application Support/ssg/ssg.sock`
(override with `SSG_SOCKET`).

- **One vocabulary.** The CLI, scripts and Lua bindings share the methods and
  parameters in `src/proto/proto.cpp`, so `ssg.bind("alt-o", "summon",
  {app = "md.obsidian"})`, `ssg summon md.obsidian` and a JSON request all build
  the same command.
- **Parameters are strict, the envelope is lenient.** An unknown parameter is an
  error, so a misspelling never passes silently. Unknown envelope fields are
  ignored, so clients can add their own.
- **Failures carry a stable code.** A failed command returns error -32000 with
  `data.code` (`timeout`, `no_previous`, `launch_failed`, `superseded`, …) for
  scripts to branch on.
- **Requests that wait reply when they finish.** `summon` replies once the app
  is in front, and `wait.front` once a given app is.

## Testing

- Unit tests cover chord parsing, the reducer (each summon path, deadlines,
  supersession, reload, Lua bindings), the protocol, the Lua runtime (bound
  functions, errors, time limits, reloads) and the socket.
- A property test runs 300 random sequences of launches, quits, activations,
  deadlines and requests. It checks that every request gets exactly one reply,
  the app list has no duplicates, and the front app comes first.
- The tests run under AddressSanitizer and UndefinedBehaviorSanitizer (the
  `asan` preset) on macOS and Linux, and under ThreadSanitizer (`tsan`).
- Replies never echo a client's raw bytes. Error messages quote at most a
  printable ASCII excerpt, ids are re-encoded, and strings are escaped, so every
  reply is valid UTF-8 JSON whatever the request held.

## Roadmap

v0.1 replaces the app-switching half of a yabai + skhd setup: summon,
previous-app, keys bound to Lua functions, a live view of windows and
screens, bench and doctor. Next, in order:

- **Window commands.** Focus a window and set its frame, from keys, Lua, the
  CLI and IPC, through one command table. Then snapping, written in Lua.
- **Setups as scripts.** A Lua function that arranges a task, such as a reader
  on the left and notes on the right, bound to a key or run from the CLI.
- **An agent skill.** A skill file, like Rex's, that teaches agents ssg's CLI
  and `--json` output.
- **Layers and layouts.** Splits, stacks across apps, floats, and the backdrop.
- **The rest of the agent surface.** An event stream with snapshot and diffs,
  `apply --plan`, and an MCP server.
