# ssg design

ssg is a window manager for macOS, for people who drive their Mac
from the keyboard and from scripts. It aims to be fast, small, and to feel like
part of macOS. This document records the decisions behind it and the shape of
the code. [research/prior-art.md](research/prior-art.md) holds the evidence
from other window managers.

## Decisions

- **SIP stays on.** ssg uses only what works with System Integrity Protection
  enabled: public APIs, the Accessibility API, and a few SkyLight calls that
  need no scripting addition. Private calls are resolved at run time.
  `ssg doctor` reports Space lookup and front-process availability.
- **macOS owns Spaces.** ssg does not create, switch or move windows between
  Spaces; the system shortcuts ("Switch to Desktop N") do that. yabai 7.1.19+
  shows SIP-on Space control is possible through synthesized gestures and
  bridged SkyLight calls, but it is undocumented and has open bugs, so ssg
  leaves it out. If it is ever added, it will be an optional capability that
  doctor reports.
- **One configuration.** A Lua file, a CLI and a JSON-RPC socket share the
  same commands. The optional status menu calls the same Lua layout
  functions and shows a read-only inspector. It never rewrites the file.
  A slow Lua callback leaves pause and reload available after 100 ms.
  Each click requests a fresh layout snapshot. During menu tracking,
  AppKit owns the attached `NSStatusItem.menu` and applies the system
  appearance even when the menu bar has a different tint.
  `--no-menu` and `--listen-only` omit the menu.
- **One native binary.** The core is C++23. Objective-C++ under
  `src/platform/` connects AppKit, NSWorkspace, window observations,
  setup and the menu. The Swift settings demo runs separately on sample data.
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

- **The core is deterministic** (`src/core/`). `reduce(state, event)` returns
  a new state and a list of effects. It wraps `reduce_in_place`, which the
  daemon and replay call directly on the state they own. Every event carries
  its time, so the core needs no clock or macOS API. It builds and tests on
  Linux.
- **The daemon performs effects** (`src/daemon/daemon.cpp`). The results come back as
  events, so every decision stays in the reducer and can be tested.
- **Timeouts are deadlines.** A step that may not finish starts a deadline.
  A `DeadlineFired` event resolves it.
- **The tap thread checks bound chords** and queues `KeyDown`. Lua, JSON,
  AX and IPC never run on it. A disabled tap tries to re-enable immediately.
  Its run loop checks liveness once per second because removing a Mach
  source can leave a sleeping loop intact. Failure starts one retry timer
  with exponential backoff from 500 ms to 30 seconds. Tap replacements
  retain the current bindings and reject events from older listeners.
- **Pause keeps observations live.** The reducer cancels pending requests,
  clears interrupted gestures and skips keys and hooks. The tap gets an
  empty chord list. A session counter invalidates queued Lua results, and
  AX workers check their layout revision before writing. On resume, the
  tiler compares window lifetimes with those seen at pause, including
  offscreen windows. Reused native numbers cannot inherit old placements.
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
  `os.execute` can keep the queue busy. At most 16 events retain snapshots
  for Lua at once. When those slots fill, ssg logs the overload and skips the
  callbacks of newly arriving events until a slot opens. All hooks for one
  event share a slot. After the last hook releases a snapshot, the daemon
  keeps at most one spare buffer. The main thread refreshes every field
  before sharing it again. Reloads have a separate limit of 16 outstanding loads.
  An excess request gets a `busy` reply. `require` loads Lua files only:
  ssg is built without `dlopen`, so no native code enters the daemon.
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
| `window.frame`, request to settled frame | move 1.6 ms, resize 18–26 ms (TextEdit) |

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
- **The cache is checked against macOS.** A notification can be lost (an app
  busy when it changed, the Mac asleep), so every app is listed again each
  60 s and when the Mac wakes. New windows are admitted immediately. A
  missing window remains in the inventory until two reliable misses at least
  100 ms apart. If WindowServer still sees the window without a single
  assigned Space, ssg allows one second for a full-screen transition.
  On exit, a resize with no destination Space triggers an app listing
  before ssg changes the window's layout membership.
  A partial read needs independent WindowServer evidence
  for that ID. A conflicting claim by another app prompts a fresh listing
  when the previous owner releases the ID.
  A known inactive Space moves the window to the off-screen inventory.
  Native ID reuse starts a new generation. Both queued effects and Lua
  commands carry the generation observed when they were issued.
- **Space transitions block writes.** Display and Space notifications
  invalidate queued work. Before AX writes, app workers share a short-lived
  check of display animation and known Mission Control overlays. The
  animation lookup is optional and overlay detection is best effort.
  After a quiet interval, stable screen samples reopen inventory reads.
  SSG waits for refreshed listings or a 400 ms deadline before reconciling
  layouts, including after a cancelled swipe. A user pause still wins.
- **An app that quits stays gone.** NSWorkspace reports quits, but its
  notifications can arrive out of order: an activation handled after the
  quit once brought Messages back as a dead pid, so every summon of it tried
  to bring forward a process that no longer existed. ssg also watches each
  app's process for its exit through the kernel (a dispatch source), and
  checks that the process still lives when it starts following an app.
- **Windows are plain data in the core.** `WindowsListed` replaces an app's
  confirmed inventory, `WindowUpdated` one window, `WindowFocused` an app's focused window.
  Events can arrive after the window closed or the app quit; the reducer
  ignores what it does not know. Each app's visible windows form one group.
  Each window has a unique id and one home, including windows on other
  Desktops. During a listing, a home for an id outside that app's previous
  windows signals a duplicate or a window owned by another app. A raise
  must match the window and sequence requested. A frame readback must
  match the window and its owner before it can update the cache.
- **One coordinate system:** points, origin at the top left of the main
  display, y down, as the Accessibility API reports windows. AppKit's screens
  are converted at the boundary (`from_appkit` in `src/core/geometry.hpp`).
- **What ssg sees.** Windows with the role `AXWindow` and a window number.
  The Accessibility API is said to report only windows on the Spaces on
  screen; that is not yet verified (tested on one Space). `standard` marks
  ordinary windows, so layouts can skip
  dialogs and panels. A window closed to the background (Spotify's, after
  Cmd-W) is not offered by the Accessibility API, so ssg does not list it.
- **Setting frames.** `window.frame` takes a target in whole points (Lua's
  fractions are rounded, or "already there" would never match) and replies
  with the frame the app settled on: Terminal snaps to its character grid,
  so 700 x 500 may land at 699 x 499. It never retries.
  - **Skip what matches.** A window already at the target gets no
    Accessibility call (`via "none"`). On the app's queue, size is set only
    if it differs (it is the slow call) and position only if it differs.
    Size goes first, so a growing window does not stick out past the screen,
    and once more after the move if the app clamped it.
  - **Remember identical outcomes.** After two matching adjusted frames or
    refusals, the same request against the same observation can be answered
    from the cache for 30 seconds. A repeated increase of more than 16 points
    with an aligned edge on each axis can teach a minimum dimension. Small
    grid snaps do not count. This learned minimum outlives the 30-second
    cache until contradicted by a smaller observation or invalidated by a
    change of lifetime or screen topology.
  - **The latest target wins.** A new target for a window replaces the one
    in flight: the old request is answered `superseded`, and its queued set
    is dropped unrun. A request for the target already in flight joins it.
  - **Every request resolves.** The platform answers a set with one
    `WindowFramed`, run, refused or dropped, except a set still queued when
    its app quits. The reducer ends a request when its window closes or its
    app quits, and at a 3 s deadline, so a hung app yields an error, not a
    wait. A frozen app costs only its own queue.
  - **Chromium and Electron apps animate resizes** while their
    `AXEnhancedUserInterface` flag is on (VoiceOver and some tools set it):
    Helium and Spotify took ~90 ms to show a resize instead of ~9. A set
    reads the flag (one call), turns it off around the set, and turns it
    back on. With the flag on, a Helium resize through `ssg window.frame`
    showed on screen in 25 ms, against 106 ms without this.
  - **Refused up front:** minimized and full-screen windows, unknown ids,
    sizes under one point, and values that are not finite or beyond 100000.
- **Hooks: `ssg.on("window.created", fn)`.** The reducer calls `fn(window)`
  for each window id that appears in an app's listing, so layouts stay in
  Lua. What counts as created:
  - **Not what was open at start.** The first listing of each app running
    when ssg started is what was already open; it runs no hook, so a restart
    or update moves nothing.
  - **Apps launched later count from their first window,** and a window that
    closes and returns (Spotify reopened) counts again.
  - **The call carries the window id;** if the window is gone when the Lua
    job runs, the function is not called.
  - **Desktops.** SkyLight says which Desktop (Space) each window is on and
    which one each display shows (`SLSCopySpacesForWindows`,
    `SLSManagedDisplayGetCurrentSpace`). These are read-only calls that work
    with SIP on. They are looked up with `dlsym` at start, and doctor reports
    them. A window an app stops listing but that the window server still has
    on a Desktop not showing is *elsewhere*: the reducer keeps it, and its
    home, out of `ssg.windows()` until it is listed again, so switching
    Desktops should be neither a close nor a create (not yet checked with a
    recording). Unverified too: whether the first visit to a Desktop after
    ssg starts reports its windows as created. A window with no Desktop, or
    one the window server no longer has, has closed.
  - **Desktop switches.** macOS does not post its Desktop-changed
    notification to ssg (a recording showed none arrive). But a switch
    activates some app, so on each activation ssg asks SkyLight which
    Desktops show, and lists windows again if that changed.
- **More hooks.** `window.closed` gets the window as last seen, with its
  home and its app's bundle id and hidden state: the reducer captures them
  before it forgets the window, and before it forgets the app when the app
  quit. All hooks for one event share a single snapshot. `window.state` fires when a window is
  minimized or restored, enters or leaves full screen, moves to another
  Desktop, or its app hides or shows (NSWorkspace hide and unhide).
- **`store.set` keeps strings across reloads.** A reload starts a fresh Lua
  state, so Lua that must remember things, such as each Desktop's layout,
  saves a string under a key and reads it with `ssg.store(key)`. The store
  holds at most 64 keys of 256 KiB, lives in the reducer's state, and ends
  with the daemon. Each snapshot keeps a reference to the store as it was
  when the event arrived. A write copies the small key index and replaces
  only the changed value. Unchanged strings are shared even if the queue
  fills all 16 slots. The spare snapshot buffer releases its store reference
  when the last callback finishes.
  - Measured filling new windows with the example config: Finder and
    Messages filled before the first 10 ms poll saw them, Helium in 20 ms,
    a reopened Spotify in 54 ms, and none moved itself back afterwards.
- **Homes and `ssg.on("window.changed", fn)`.** A window's home is where ssg
  last put it, or where it was when ssg first saw it; Lua reads it as
  `w.home`. Snap-back, floating and which apps float are policy, in Lua; the
  reducer only reports that you moved a window:
  - **Only mouse drags count.** The event tap reports the left button going
    down and up, and whether the pointer travelled more than 4 points in
    between; it passes the events on untouched. A window that moves away
    from home while the button is down is dragged. One that moves while ssg
    sets its frame, or with no button down (the app moved itself, or a key
    did), is not, and neither is one that moves after a click, such as the
    zoom button.
  - **Swap on release.** The tap skips mouse motion events. Lua checks
    the release position against the source tile first so a drop on a
    group leaves its tabs alone. Scroll uses the visible columns when
    overflow windows share an edge. Split reapplies size constraints
    after a swap.
  - **At the release, at once,** the hook runs once for each window dragged
    away from home, as yabai does: no timer. An app reports a move after it
    makes it, so a quick flick can be reported after the release; a move
    within 250 ms of a release that ended a drag counts too, and runs the
    hook when it arrives.
  - **A set that lands moves home,** to the frame the app settled on, so
    snapping a window with a key makes that its new home.
  - Measured with TextEdit: a dragged window was back home 24-25 ms after the
    release, a resized one 15-20 ms, timed by polling `ssg state` (a few ms
    per poll included).
- **Layouts are Lua: `ssg.tile`.** The module ships inside the binary
  (src/config/lua/ssg/tile.lua, embedded at build time and registered in
  `package.preload`). A config's own folder is on `package.path`, so users can
  write their own modules. Each Desktop on each display has a layout, also
  when one Desktop spans every display ("Displays have separate Spaces"
  off): each display lays out its own windows.
  - **stack** fills the screen with each window that opens and sends a
    dragged window home: the behaviour ssg had before layouts.
  - **bsp** splits a tile along its long side for each new window: the
    focused window's, if ssg still sees the previous window focused when the
    new one appears, else the largest.
  - **Groups** let a BSP leaf hold several windows across apps. Cycling a
    group issues just a focus request. Subtree minima constrain the cut.
    An infeasible branch shares its bounds until the split fits again.
  - **scroll** advances the visible strip by a discrete column. Overflow
    shares edge frames. All windows stay on the Desktop.
  - **float**, per window or per app, keeps a window out of its layout.

  A display UUID and Space identify a layout. Ambiguous or absent UUIDs
  fall back to the numeric display ID. The first usable screen sample can
  publish immediately. Changes need two matching samples, with 50 ms
  rechecks bounded to eight attempts. After that, SSG reopens inventory
  reads and retries unavailable geometry with a backoff capped at two
  seconds. Writes stay gated until the display is stable. The main
  thread accepts the final screen snapshot in the same turn as reopening
  the layout gate.
  Hooks delayed during refresh see the settled snapshot, and only windows
  with the same generation receive their pending callbacks.

  One reducer event shares one immutable snapshot across its Lua calls.
  When the same hook handles several windows, the built-in BSP hooks can
  arrange each affected workspace once and save once. A second hook or
  replacement layout keeps the ordinary call order. Bounded undo and redo
  keep layout structure, frames and window generations in the Lua session.
  Consecutive edits can share the same window order and generation map.
  A split adjustment stores the changed entries against a complete tree,
  so replay never has to walk earlier edits. Replay copies the order and
  tab lists before changing them, skips closed windows and refuses
  incompatible geometry or new lifetimes.

  The module owns the hooks. A window joins a layout when it opens, leaves
  when it closes, is minimized, goes full screen or hides, and moves between
  layouts when it changes Desktop. Letting go of a drag in bsp
  swaps the window with the one under the pointer; dragging an edge moves
  the split along that edge; any other drag goes back to the tile. Loading
  moves nothing, and frame updates never arrange: only an open, close, state
  change, key or drag end does. Each Desktop's layout is saved with
  `store.set` after each change, so `ssg reload` keeps it. Tile edges are
  rounded, not sizes, so neighbours never overlap by a point.
- **Failures from keys and hooks are logged.** A command with no client to
  answer logs its failure code and message (ids, never titles); a superseded
  request is not a failure.
- **Focusing a window** raises it within its app (`AXRaise`, `AXMain`), and
  once the raise lands, activates its owning process if needed. The raise
  has a 1.5 s deadline. Once the owner is frontmost the reducer requests a
  fresh focused-window read and waits up to 1.1 s for the exact target.
  A mismatched readback schedules a bounded recheck inside that deadline.
  A newer focus or summon supersedes this intent. A late observation from
  an old sequence or window lifetime cannot settle the replacement.
- **Against yabai,** on the same floating TextEdit window, timing the whole
  command from the shell (December 2026, 30 runs): move p50 5.7 ms (yabai
  10.0); move and resize p50 8.2 ms (yabai 16.4, two commands). Both make
  the same Accessibility calls; ssg saves a process per step and skips
  unchanged calls. Physical footprint: ssg 5.3 MB, yabai 9.1 MB just
  started, with no windows managed.

### Summon

`summon` does what clicking an app in the Dock does, and confirms it:

- **Shows a window, activates, or does nothing.** An app with a window
  showing is activated. An app that runs with none showing (closed to the
  background, like Spotify, Messages or Discord after Cmd-W, or all
  minimized) is reopened through LaunchServices, which sends the Dock's
  reopen event; activating alone would change only the menu bar. An app in
  front counts as "already in front" only if it shows a window.
- **Launches what is not running,** unless the request says `launch = false`;
  then it fails with `not_running`.
- **Replies when it worked:** when the app becomes active, or, for an app
  already in front, when its window shows. Measured: reopening Spotify takes
  23–34 ms; Messages takes ~360 ms to rebuild its window.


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

### Distribution

- **The daemon is an app bundle.** macOS keys an Accessibility grant to a bundle
  id for an app, and to the path for a bare executable (TCC's `client_type` 0
  and 1). Homebrew and Nix give each version its own path, so a bare `ssg`
  would lose its grant on every update. Releases therefore hold
  `libexec/ssg.app`, and `bin/ssg` links into it. macOS attributes the process
  to the bundle even when launchd starts it through that link.
- **One setup window.** The launchd service owns the window and requests
  access on a click. The CLI and installer never independently open Settings.
  While visible, the panel rechecks trust in case the system notification
  comes early. Once granted, window observers and shortcuts start in place.
  On revocation, SSG discards window data, dismisses the inspector and
  completes pending window operations with an error. The first listing for
  each running app after a new grant seeds the inventory silently.
  The development installer uses the same bundle layout, Hardened Runtime
  and Apple Events entitlement. It checks the previous signing requirement
  before replacing a signed app.
- **One certificate, for good.** The grant also records the code requirement of
  the build it was given to: `dev.ssg` signed by the certificate in
  `packaging/certificate.pem`. Checked on macOS 27: a second build at another
  path, with the same id and certificate, held the grant without asking. The
  certificate is self-signed, as yabai's and AeroSpace's are; a Developer ID
  would add notarization and cost every user one new grant.
- **Hardened runtime,** so that no other process can load code into one that
  holds Accessibility (`DYLD_INSERT_LIBRARIES`). The one entitlement lets
  scripts a config starts send Apple events, which macOS would otherwise refuse
  without asking.
- **`ssg service` names its program as you called it,** not where the link
  leads, so launchd follows a package manager's link to the new version.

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
- **A state reply describes a single step.** Its only effect, `ReplyState`,
  writes the public fields directly to JSON on the main thread before the
  next event. Only the resulting string goes to the socket thread. Traces
  count it as a `Reply`.

### Checked plans and streams

`apply` accepts one ordered list of frames and an optional focus. The
revision is a JSON-safe content fingerprint computed from window lifetime,
geometry, limits, visibility and screen topology. Title and recency changes
leave it alone. A generation addresses one lifetime. Both guards are
optional for immediate requests and filled from a Lua callback’s snapshot.

Validation of the complete plan precedes dispatch in the same reducer step.
No other request can interleave the checks and the emitted effects. The
individual app queues still complete independently. Each client plan
collects results into ordered reply slots. The final slot releases the
report, including adjustments, refusals, timeouts and superseded requests.
No rollback is attempted. At most 64 client plans can wait concurrently.
`sync` observes the state at its position in the reducer queue. Use the
plan reply for completion of the corresponding platform operations.

The CLI and `api call` use the same operations for inspection, layout
planning, waits, verification and restore. `space` projects the daemon state
without titles. Ownership follows the largest intersection, with zero for
offscreen. On the default macOS socket the CLI samples WindowServer bounds
in front-to-back order. Rectangle subtraction yields disjoint free regions
and uncovered window fractions. A check requires matching ID, PID and
frame. WindowServer and AX reads are separate observations and cannot
guarantee a future click. `tile` uses bounded weighted splits with shared
rounded edges and checks its global frames through a dry-run apply.
`save` captures eligible refs and frames, focus, the layout and display
revisions and a socket identity. `restore` intersects that snapshot with
successful readbacks and current lifetimes. It builds an inverse using a
fresh revision, only for frames still at the readback value. Focus has a
separate reducer precondition because a focus change leaves the layout
revision intact. The apply receipt records the previous focus at dispatch.
Restore verifies it against the save and refuses to supersede pending focus
or summon requests. Per-display revisions isolate topology changes to
intersecting windows. A named task serializes local writers with a directory
lock and atomically replaces its private receipt file. Each explicit step
checks baseline or last observed geometry. Successful readbacks replace
prior entries for the same lifetime. The first displaced focus persists
across steps. A pending write after a crash is never inferred from geometry.

A compound ready wait follows one generation and the screen list from an
all-channel subscription. It evaluates the same placement predicates as
verify after each delta. Lost events invalidate the quiet interval. A fresh
snapshot on the same daemon can restart it within the original deadline.

A `subscribe` request registers and snapshots in the same main-queue turn.
For a scoped read, `snapshot_only=true` returns just that projection without
creating a listener.
The result has sequence zero. Subsequent `event` notifications are numbered
per connection. Window deltas carry changed rows, removed IDs and order
when needed. Focus, app and screen updates replace those projections.
Subscribers share projection work. Queued output is bounded to 4 MiB per
client and 32 MiB across clients. When the shared limit is reached,
SSG disconnects the reader with the largest backlog first. A disconnected
reader can reconnect for a fresh baseline. With no listeners, publishing returns
without building a projection. Lua layout explanations run on the Lua
queue using the same window snapshot as the native part of the report.
The daemon resolves `explain` with `{"focused":true}` on the main queue,
including for ignored windows and dialogs. `pause`, `resume`
and `toggle` return `{"paused":true}` or `{"paused":false}`. Both
`state` and `doctor` include that flag. A paused daemon rejects
window-changing commands with `paused` and still accepts dry runs.

## Testing

- Unit tests cover chord parsing, the reducer (each summon path, deadlines,
  supersession, reload, Lua bindings), the protocol, the Lua runtime (bound
  functions, errors, time limits, reloads) and the socket.
- On macOS, `ssg_daemon_tests` links the production daemon against a
  simulated desktop. It exercises the main queue, Lua, menu actions, drag
  release, pause and resume, Space changes and shortcut recovery without
  moving any real windows or requesting Accessibility.
- **Invariants are code.** The daemon and replay run `InvariantChecker`
  after every event. It checks app recency, unique ownership, grouping,
  homes, pending operations and queue limits. The lookup tables grow with
  the desktop. Reuse requires the same set of apps, the same window IDs
  and owners in order (including off-screen windows), and the same home
  keys. A changed focus map or rebuilt index prompts a fresh ownership
  check. Each pending frame carries a window position as a hint. The
  reducer verifies the ID there and searches by ID if the list has moved.
  A sorted check diagnoses failures and independently verifies the fast
  path in debug and fuzz builds. `violation(state)` runs
  a single check without any prior state. The daemon logs a broken invariant
  once with the event that broke it and stops a debug build.
- A property test runs 300 random sequences of launches, quits, activations,
  window listings and moves, pointer presses, platform answers, deadlines and
  requests. It checks the invariants after every step, that every request
  gets exactly one reply, and that nothing is left pending.
- **Fuzzing.** `ssg_reduce_fuzz` does the same with libFuzzer choosing the
  sequence. A fuzz build instruments every library, so libFuzzer is guided
  by the reducer's own branches. It found one bug so far: an app reported active before its
  launch was left out of the recency order. Live traces show macOS reporting
  the launch first, but events from different sources can arrive in any
  order, so the reducer now handles both.
- **Recordings.** `ssg daemon --record FILE` writes each reducer event as a
  JSON line. It blanks title fields and pointer coordinates and replaces
  nonempty store values with a marker. An empty value still deletes its key.
  Other command arguments and error messages retain their text, with control
  characters escaped. Lua results and timers arrive as separate events, so
  `ssg replay FILE` can check reducer decisions with those fields redacted.
  Every event type round-trips in the tests, and a line without a known `type` is refused
  rather than guessed. A recording rotates only a regular file, and never
  truncates one it could not move aside; a daemon that cannot take the
  socket leaves the recording alone.
- **Layouts are tested in the real Lua runtime** (src/config/tile_test.cpp)
  against a simulated Mac, where frame commands land and `store.set` is
  kept. A property test runs 60 random sequences of opens, closes, minimizes,
  swaps, drags, grows, balances and layout switches, and checks after every
  step that the tiled windows stay inside the screen, never overlap, and
  cover it.
- The tests run under AddressSanitizer and UndefinedBehaviorSanitizer (the
  `asan` preset) on macOS and Linux, and under ThreadSanitizer (`tsan`).
- **CI runs every check at once** (.github/workflows/ci.yml): formatting,
  lua-language-server over ssg.tile and the example config against the
  types of the `ssg` API (src/config/lua/meta), shellcheck, actionlint,
  clang-tidy with its bug-finding checks, the release, asan and tsan presets
  on macOS, debug and asan on Linux, and a minute of each fuzzer. Each job runs a `just`
  task in the flake's CI shell, so a failure reproduces locally with the
  same command and the same tools.
- Replies never echo a client's raw bytes. Error messages quote at most a
  printable ASCII excerpt, ids are re-encoded, and strings are escaped, so every
  reply is valid UTF-8 JSON whatever the request held.

### Cost of the layout and automation changes

Measured on Apple silicon with Apple Clang 21, release builds, December
2026. Each number is the median of three alternating runs of the
[synthetic benchmark](../bench/benchmark.cpp). Each run takes the median
of nine warmed batches. Times are microseconds per operation and exclude
sockets and macOS Accessibility. The baseline is commit `3a8805b`.

| Workload | Baseline (µs) | Initial layout and automation changes (µs) |
|---|---:|---:|
| Reducer event, 36 windows | 0.068 | 0.074 |
| Reducer event, 400 windows | 0.392 | 0.402 |
| App listing | 0.314 | 0.395 |
| State reply, 64 windows | 4.68 | 7.75 |
| JSON-RPC round trip | 0.363 | 0.379 |
| Lua mark or jump | 0.672 | 0.742 |
| Tiling key, 12 windows | 15.18 | 21.34 |
| Replayed event | 0.149 | 0.167 |
| Checked 32-window plan and simulated readbacks | — | 9.24 |
| BSP burst opening and closing 32 windows | — | 253.33 |

The state payload grew by about 69% with lifetime, eligibility, home,
constraint and revision data. Use a scoped snapshot for window automation.
The tiling workload now records undo history by default. Set `history = 0`
to disable it. The burst checks command counts so an extra layout pass
fails the benchmark even when machine load makes timings noisy.

### Optimizing the same layouts

These are medians of seven alternating release runs on the same Mac.
Both builds used the same fixtures, with matching command, effect and
reply byte counts. The baseline here is the working tree with the layout
and automation changes above, immediately before the optimization pass.
The [benchmark instructions](../README.md#measuring-performance) cover
both the normal and `--scale` runs.

| Workload | Before | After |
|---|---:|---:|
| Event, 36 windows | 71.81 ns | 55.81 ns |
| Event, 400 windows | 393.53 ns | 251.57 ns |
| Event, 1,024 windows | 9.22 µs | 0.72 µs |
| App listing | 387 ns | 395 ns |
| State reply | 7.58 µs | 7.73 µs |
| JSON-RPC round trip | 359 ns | 347 ns |
| Lua mark or jump | 737 ns | 631 ns |
| Tiling key | 21.11 µs | 20.98 µs |
| Replayed event | 164 ns | 145 ns |
| 32-frame plan, 32 windows | 9.89 µs | 7.05 µs |
| 256-frame plan, 256 windows | 505 µs | 225 µs |
| 256-frame plan, 1,024 windows | 3.14 ms | 0.48 ms |
| BSP burst | 248 µs | 247 µs |
| Capture and release 16 queued snapshots | 67.18 µs | 5.31 µs |
| Saved string data, same queue | 4.25 MiB | 0.25 MiB |
| Extra Lua heap for 32 split edits, 128 windows | 450.25 KiB | 28.73 KiB |
| Peak resident memory of the normal benchmark | 7.50 MiB | 7.20 MiB |
| Peak resident memory of the scale benchmark | 14.28 MiB | 6.53 MiB |

The large event gain comes from avoiding a full sort on every event
above 512 windows. Snapshot sharing helps most when callbacks queue up
and the saved strings stay the same. Each changed value still occupies
space until readers of the old version finish. The process measurements
use `/usr/bin/time -l` and include the benchmark itself. None of these
timings measures how long an app takes to move its own windows.

## Scope

[Checked setups](../examples/reading.lua), groups, layout history and
discrete scrolling use ordinary window frames and focus. The
[agent skill](../skills/ssg/SKILL.md) teaches agents to use the CLI.
`ssg api` exposes JSON operations backed by the same local daemon as
the other commands. Continuous animated scrolling and virtual
desktops remain outside these layouts.
