# ssg

A fast, keyboard-driven window manager for macOS, scriptable from Lua,
the shell and agents. It works with System Integrity Protection on.

Summon an app by key, return to the previous one, tile or stack the windows of
each Desktop, and bind keys to Lua functions built from the same pieces.
[docs/design.md](docs/design.md) says how it works and what comes next.

## Install

ssg needs macOS 14 or later, on Apple silicon or Intel. With Homebrew, install
it and start it at login with two commands.

```sh
brew install phongndo/tap/ssg
ssg service start
```

Click **Allow Access** in SSG and turn on **SSG** in Accessibility settings.
Setup closes automatically. Press
<kbd>Option</kbd>+<kbd>F</kbd> for Finder and <kbd>Option</kbd>+<kbd>Q</kbd>
to switch back. The service runs now and at login. It creates
[`~/.config/ssg/init.lua`](examples/init.lua) only if you have no config.
Edit it and run `ssg reload` to change the shortcuts.

### Without Homebrew

The installer checks the archive's SHA-256 and signature, puts the same
[signed build](https://github.com/phongndo/ssg/releases/latest) in
`~/.local/share/ssg` and links it from `~/.local/bin/ssg`.

```sh
curl -fsSL https://github.com/phongndo/ssg/releases/latest/download/install.sh | sh
"$HOME/.local/bin/ssg" service start
```

With Nix on Apple silicon, run `nix profile add github:phongndo/ssg`
followed by `ssg service start`.

### Update and remove

Update with `brew upgrade ssg`, the script again, or `nix profile upgrade ssg`,
then move the running ssg to the new version:

```sh
ssg service restart
```

Updates with the same signing identity normally keep Accessibility access.
To remove ssg, run
`ssg service stop` first, then `brew uninstall ssg`, `nix profile remove ssg`, or
`rm -r ~/.local/share/ssg ~/.local/bin/ssg`.

### Home Manager

The flake has a module that installs ssg, writes its config and runs it at
login, in place of `ssg service`:

```nix
# flake inputs
ssg = {
  url = "github:phongndo/ssg";
  inputs.nixpkgs.follows = "nixpkgs";
};

# Home Manager configuration
imports = [ inputs.ssg.homeModules.default ];
programs.ssg = {
  enable = true;
  config = ./init.lua; # or the Lua itself, or leave it out and write the file yourself
};
```

After a switch that changes only the config, run `ssg reload`.

### Verify a download

Each release file has a [build provenance attestation](https://docs.github.com/en/actions/concepts/security/artifact-attestations),
which ties it to this repository's release workflow:

```sh
gh attestation verify ssg-v0.3.0-macos-universal.tar.gz --repo phongndo/ssg
```

ssg is signed, but not notarized by Apple. The installs above are not affected; if
you download the archive in a browser, macOS refuses to open it until you run
`xattr -dr com.apple.quarantine` on the folder.

## Use

```sh
ssg service start               # runs ssg now and at login; also stop, restart, status and log
ssg doctor                      # permissions, event tap, config
ssg pause                       # release shortcuts and leave windows in place
ssg resume                      # reconcile changes on the current desktop
ssg toggle                      # switch between paused and active
ssg summon md.obsidian          # md.obsidian in front in 3.9 ms (via activate)
ssg summon com.spotify.client   # closed to the background? reopened, as the Dock does
ssg summon md.obsidian launch=false   # only if it is already running
ssg focus.previous
ssg window.frame 4242 x=10 y=40 w=800 h=600   # window 4242 at 10,40 800x600 in 8.2 ms (via set)
ssg window.focus 4242
ssg state                       # everything ssg knows, as JSON; window ids are here
ssg windows app=com.apple.finder --json
ssg explain 4242                # native facts and the layout rule that matched
ssg explain focused             # inspect the front app's focused window
ssg wait focus 4242 timeout_ms=2000
ssg subscribe windows --reconnect
ssg apply --plan desk.json      # preview
ssg apply desk.json             # apply and wait for the results
ssg reload                      # after editing the config
ssg check                       # whether the config loads, without the daemon
ssg bench com.apple.finder md.obsidian -n 50
```

- **Output.** Every method takes `--json` and prints the raw result.
- **Exit codes.** 1 means the command failed and 3 means the daemon is not
  running.
- **Raw requests.** `ssg call <method> '<json params>'` sends a request as is.

The config is `~/.config/ssg/init.lua`, or `$SSG_CONFIG` if set.
[examples/init.lua](examples/init.lua) is a starting point:

```lua
ssg.bind("alt-o", "summon", { app = "md.obsidian" })
ssg.bind("alt-s", "summon", { app = "com.spotify.client", launch = false })  -- never launches it
ssg.bind("alt-q", "focus.previous")

-- A key can run a Lua function. This one is a mark: alt-shift-m remembers
-- the front app and alt-' brings it back.
local mark
ssg.bind("alt-shift-m", function() mark = ssg.front() end)
ssg.bind("alt-quote", function()
  if mark then ssg.summon(mark) end
end)

-- Put the focused window on the left half of its screen. The example config
-- has the full version (ssg.tile), with gaps, the other halves and zoom.
ssg.bind("alt-shift-h", function()
  local w = ssg.focused()
  if not w then return end
  local v = ssg.screens()[1].visible
  ssg.run("window.frame", { id = w.id, x = v.x, y = v.y, w = v.w / 2, h = v.h })
end)
```

| Lua | |
|---|---|
| `ssg.bind(chord, method [, params])` | bind a key to a command, such as `"summon"` |
| `ssg.bind(chord, function)` | bind a key to a Lua function |
| `ssg.on("window.created", function)` | call `function(window)` for each window that opens while ssg runs |
| `ssg.on("window.changed", function)` | call `function(window)` after you drag or resize a window with the mouse and let go |
| `ssg.on("window.closed", function)` | call `function(window)`, as last seen (with its `home`, `app` and `hidden`), when a window closes or its app quits |
| `ssg.on("window.state", function)` | call `function(window)` when visibility, Desktop, role or size constraints change |
| `ssg.on("screen.changed", function)` | call `function()` when the list returned by `ssg.screens()` changes |
| `ssg.front()` | the front app as `{ bundle_id, path, pid }`, or nil |
| `ssg.apps()` | the running apps, most recently active first |
| `ssg.summon(app)` | bring an app forward: a bundle id, or a table from `front()`/`apps()` |
| `ssg.run(method [, params])` | run any command a key can, such as `"window.frame"` or `"window.focus"` |
| `ssg.windows()` | windows on screen with `id, generation, pid, app, title, frame, home, space, standard, subrole, minimized, fullscreen, focused, hidden, min_w, min_h, max_w, max_h`; `home` is where ssg last put the window, `space` its Desktop |
| `ssg.focused()` | the front app's focused window, or nil |
| `ssg.screens()` | displays with `id, uuid, name, frame, visible, space`, the main one first; `space` is the Desktop it shows |
| `ssg.plan()` | start a checked arrangement against this snapshot, with chainable `:frame(window, rect)`, `:focus(window)` and a final `:apply()` |
| `ssg.revision()` | opaque version of display geometry, window membership, eligibility and frames |
| `ssg.pointer()` | `{ x, y }`: where the left button last came up |
| `ssg.store(key)` | the string kept with `ssg.run("store.set", { key = k, value = v })`, or nil; kept across reloads |

Functions read apps, windows and screens as they were when the key was
pressed. Frames are in points from the top left of the main display. Lua state, such
as a mark, lasts until the config reloads. Commands a function issues run after
it returns, in order. A command from a key or a hook that fails is logged
(`ssg service log`).

Layouts are written in Lua on these pieces. The ones that ship with ssg are
in the `ssg.tile` module; each Desktop has its own:

| Layout | |
|---|---|
| `stack` | each window fills its display when it opens or moves to that display. Drag or resize it on the same display and it returns to its saved position |
| `bsp` | each window gets a tile: a new one splits a tile in two, the largest unless focus hasn't moved yet |
| `scroll` | experimental, fixed-width columns. Windows beyond the viewport share the edge columns. `tile.scroll(1)` and `tile.scroll(-1)` step through them. |

```lua
local tile = require("ssg.tile")
tile.setup { layout = "stack", gap = 10, float = { "com.apple.systempreferences" } }
ssg.bind("alt-slash", function() tile.layout("bsp") end)
ssg.bind("alt-shift-h", function() tile.move("left") end)  -- snap left, or swap left
```

In bsp, drop a window on another to swap them, and drag an edge to resize.
`tile.float()` keeps a window where you put it. Dialogs, panels, minimized
and full-screen windows, and the apps listed in `float`, are left alone. Loading the config moves nothing, and `ssg reload` keeps each
Desktop's layout. The module is [src/config/lua/ssg/tile.lua](src/config/lua/ssg/tile.lua);
a module of your own beside `init.lua` loads with `require` too. The example
config binds the rest: `tile.zoom`, `tile.cycle`, `tile.grow` and
`tile.balance`.

### Menu bar and pause

Click the menu bar icon to see SSG’s version and status, the active display,
current layout and managed window count. The menu follows your Mac’s light
or dark appearance. Choose **Layout** to switch between Stack, Split and Scroll.
**Undo Layout Change** and **Redo Layout Change** use the same per-Desktop
history as Lua. Layout controls appear when your config calls `tile.setup`.
**Inspect Focused Window…** shows the window's app, placement, size and
the reason it was tiled, floated, ignored or suspended. A matching rule
is numbered from 1 in the order it appears in `rules`.

**Pause SSG** releases bound keys and stops automatic and requested
window changes. Queries, plan previews and config reloads still
work. SSG keeps track of windows that open or close. **Resume SSG** uses
the current inventory to refresh layouts, preserving manual Stack snaps.
Pause lasts until resume or a daemon restart. Use `ssg service start --no-menu`
for keyboard and CLI control alone. Listen-only mode also omits the menu.

If macOS disconnects the keyboard listener, SSG retries automatically.
Check `ssg doctor` for the current listener and Accessibility status.
During a Desktop or display change, SSG waits for a stable layout before
moving windows. If you press a Lua shortcut during
the switch, press it again once the Desktop settles. SSG discards the
keypress to avoid acting on a different window.

### Drag to swap

In Split and Scroll, drag a tiled window by its title bar and release over
another tile to swap them. In Stack, a drag within one display returns the
window to its saved position by default. Move it to another display and
Stack fits it to that display’s usable area and gaps. Other windows keep
their manual snaps.

SSG 0.2.1 removes focus and drag outlines. Existing `ssg.highlight(...)`
calls and `drag_preview` settings still load and can be removed.

### Layout controls

In BSP, `tile.group("right")` puts the focused window in its neighbour’s
tile, even across apps. `tile.next_in_group()` and `tile.previous_in_group()`
raise a member without resizing the group. `tile.ungroup()` splits it out.
The layout respects known minimum sizes. When a split cannot fit, its two
branches share that rectangle until space returns.

`tile.undo()` and `tile.redo()` restore edits for the current Desktop.
History keeps up to 32 edits in memory by default and clears on config
reload. If the usable screen changes or a new window would be affected,
you can retry when the Desktop matches again. History cannot reopen
closed windows or restore a frame to a replacement window.

For more control, replace the example’s `tile.setup` call with your own.

```lua
tile.setup {
  layout = "bsp", gap = 8, columns = 2, history = 32,
  single = { width = 0.8, max_width = 1440, center = true },
  displays = { ["YOUR-DISPLAY-UUID"] = { layout = "stack" } },
  rules = {
    { app = "com.apple.finder", title = "^Downloads$", mode = "float" },
    { subrole = "AXDialog", mode = "ignore" },
  },
}
```

Use the UUID from `ssg state`. Rules match in order and accept `tile`,
`float` or `ignore`. Titles use Lua patterns and are evaluated on admission
and reflow. Renaming a window alone does not rearrange the screen.

On macOS 27, closing an app during Mission Control can leave space reserved
for a hidden Dock. If the bottom Dock is set to auto-hide and the space
persists, ssg briefly shows its own Dock icon to refresh the usable area.
`ssg.tile` restores shortened windows when the space returns. Your Dock
preferences stay unchanged.

### Checked arrangements

[examples/reading.lua](examples/reading.lua) puts Preview and Notes side by
side and focuses Notes. Copy it beside `init.lua` and bind it with
`ssg.bind("alt-r", (require("reading")))`. The function looks up both windows
each time. Lua commands run after the callback and report errors to the log.

For the CLI, start with `ssg state --json`. Copy the current `revision` and
each target’s `id` and `generation` into a JSON file like this one.

```json
{
  "revision": 123,
  "frames": [
    {"id": 42, "generation": 7, "x": 0, "y": 25, "w": 800, "h": 600}
  ],
  "focus": {"id": 42, "generation": 7}
}
```

Preview with `ssg apply --plan desk.json`. Apply the same file with
`ssg apply desk.json`. Use `-` to read stdin. A plan accepts up to 256
distinct frames and an optional focus target. Omitting a guard or setting
it to zero accepts the current version. Include both guards when reusing
observations. An invalid row rejects the whole plan before any moves.
After dispatch, macOS can adjust or refuse individual changes. Check
`changes` in request order for the target, actual frame and status.
A partial failure sets `complete` to false and exits 1. Successful changes
remain in place. An adjusted frame counts as a completed change.

### Agents and the CLI

Run `ssg skill install` in a terminal to choose which agents get the
[SSG skill](skills/ssg/SKILL.md). Press Enter to accept the detected
harnesses, type `list` to see all names and paths, or enter names or row
numbers separated by spaces. Type `all` for every destination or `q` to
cancel. The skill asks the CLI for its [guide](skills/ssg/guide.md), so
updating SSG updates the instructions. Installation works offline and
leaves agent settings and startup hooks alone.

```sh
ssg skill install                     # interactive picker
ssg skill install --auto              # detected harnesses only
ssg skill install codex claude agy    # choose by name
ssg skill install --all --dry-run     # preview every path
ssg skill install --all               # include undetected harnesses
ssg skill status --all --json
ssg skill show
ssg skill remove --agent codex
```

**`--all` can create directories for harnesses you don't have.** Use
`--auto` to select harnesses with a command on `PATH` or a recognized
configuration directory. SSG checks for these without starting any agents.
Scripts can pass names, repeat `--agent NAME`, or use `--auto` or `--all`.
An unattended install requires a selection. A dry run defaults to detection.
Add `--project` to use paths under the current directory.

SSG groups harnesses by [skill directory](https://github.com/vercel-labs/skills/blob/main/docs/agents.md).
Codex, OpenCode, Pi and other readers of `~/.agents/skills/ssg` share a single
file. Installing or removing that file affects every reader. Claude Code uses
`~/.claude/skills/ssg` or the directory under `CLAUDE_CONFIG_DIR`. Run
`ssg skill status --all --json` to inspect each target's `path`, `harnesses`,
`detected` names and `state`. Installation upgrades an unchanged copy from
0.2.0 through 0.2.3. Installation and removal preserve manual edits and
report conflicts for selected links.

Use SSG to find and position windows around a task, for example to put a
browser preview beside an editor. Use the app's own tools for work inside
the window. Start with `ssg space` for a table or add `--json` for scripts.
Both omit titles, configuration and bindings. Filters combine.

```sh
ssg space --json
ssg space app=com.apple.Safari focused=true --json
ssg space screen=2 --json
```

The display with the greatest overlap owns a window. Screen 0 means
offscreen. Display `frame` covers the whole screen and `visible` excludes
reserved space. With native window data, `free_regions` gives disjoint
unoccupied rectangles in descending area order. Windows include a front-first
`z_index`, overlapping windows above them in `covered_by` and an estimate of
the uncovered, on-screen fraction of their frame in `visible_percent`.

Each window's `ref` combines its ID and generation. Replace these examples
with values from your snapshot. To focus a window and verify the result,
use `ssg window.focus 42@7` followed by `ssg wait focus 42@7`. The same
reference works with `window.frame`, `wait window` and `wait absent`.
`window.focus` and `window.frame` also accept `ref=42@7`.

```sh
ssg tile screen=2 revision=123 42@7 56@9 gap=10 --json > desk.json
ssg apply --plan desk.json
ssg apply desk.json
```

`tile` checks the arrangement with the daemon and prints an
apply-ready plan. Only the last command moves windows. One target fills the
display's usable bounds. Multiple targets share the width in order, with
`gap` points around and between them (default zero). An `app=BUNDLE` target
must match exactly one window. The optional `revision` guards the snapshot
used to select the windows. The output always includes revision and lifetime
guards. Add `focus=42@7` to explicitly focus a tiled window. While paused,
inspection and previews still work.

Use `weights=3,2` for a 60/40 split, or `cols=2` for a grid in row order.
Each column can have a weight. A short last row fills its width. Repeat
`screen=N` for another display. Each group uses that display's usable
bounds, including negative origins. All groups are checked together.

Choose `region=left|right|top|bottom` to occupy one half of a display.
With `layout=master-stack`, the first target goes on the left and the
remaining windows stack vertically on the right. Its default split is 3:2.
The planner redistributes available space within known size bounds. If
every window reaches its maximum, leftover space remains unused.

### Temporary layouts

A named save can span several agent processes. Use a unique name and
associate each authorized step explicitly. Read a new revision after each
move. Review the preview before committing the restore.

```sh
ssg save review
ssg tile screen=2 42@7 56@9 78@3 layout=master-stack focus=42@7 --json > desk.json
ssg apply --task review desk.json
ssg wait 42@7 --focused --visible screen=2 quiet_ms=200 timeout_ms=5000
ssg verify 42@7 --focused screen=2 min_visible=95
# After the task
ssg restore review
ssg restore review --apply
```

The CLI keeps private, title-free receipts in `~/.ssg-tasks`. Existing names
are never overwritten by save. A task can touch up to 256 windows. Only
tagged apply calls contribute changes. A completed restore removes the
record. If an agent exits during a tagged apply, SSG reports `interrupted`
and only considers confirmed steps. Failed or timed-out moves appear
in `skipped` as `apply_incomplete`. SSG retains the record for inspection.
An app-adjusted restore also retains its latest actual frame for a retry.
Use `ssg forget review` to discard that record without moving windows.

In `api call`, pass `{"name":"review"}` to `save`, `restore` or `forget`,
and add `"task":"review"` to the apply plan. Apply and restore preview by
default through the API. Set `"dry_run":false` to commit.

For a single apply you can also keep the save and receipt yourself. Use a private temporary directory for the files, or keep both values
in memory. Replace the example references and screen IDs with your own.

```sh
ssg save --json > before.json
ssg tile screen=2 42@7 56@9 weights=3,2 gap=10 screen=1 78@3 focus=42@7 --json > desk.json
ssg apply desk.json --json > result.json
ssg wait settled 42@7 quiet_ms=150
ssg verify 42@7 --focused --visible screen=2
# Perform the task, then preview and commit the guarded restore.
ssg restore before.json result.json
ssg restore before.json result.json --apply
```

Check each exit status. Keep the receipt even on a partial apply. Restore
requires the same daemon session. It skips changes touching a reconfigured
display or Desktop. Unrelated displays can change. It checks that the two
files share a starting revision and only reverts successful changes whose
actual frames still match. It restores focus only if the task explicitly
changed it, focus matched the save when the plan began and the task window
still has focus. A daemon without previous-focus readback skips that part.
Skipped changes appear in
`skipped` and return exit 1. The command never reopens closed windows or
switches Desktops. Restore checks exact frames unless you explicitly
allow drift per coordinate, for example with `tolerance=1`.

With a ref as its first argument, `wait` watches focus, visibility, screen
and frame together for a quiet interval. Use `"condition":"ready"` in JSON.
A lost event restarts the interval from a fresh snapshot on the same
daemon, with up to three retries inside the original deadline.

`ssg wait window app=com.apple.Safari` returns an observed window reference.
Add `new=true` to require a lifetime outside the initial snapshot. Use
`ssg wait frame 42@7 frame=-900,30,800,600 tolerance=2` to wait for geometry.
`wait settled` observes the layout revision, or a single window's frame when
given a reference. A quiet interval is evidence of stable geometry. Check
focus and position again immediately before acting. All waits use events
and accept `timeout_ms` (default 2000, maximum 60000). Keep `quiet_ms`
shorter than the timeout. Waiting for a missing frame ref returns
`stale_window` immediately.

`ssg verify 42@7 --focused --visible screen=2 frame=-900,30,800,600 tolerance=2`
checks the supplied fields in one snapshot. Tolerance is per coordinate in
points and defaults to zero. Visibility means a window intersects a display
and is neither hidden nor minimized. It may still be covered. Mismatches
return the observed row, `complete=false`, a list of fields and exit 1.

Add `revision=N` to reject a changed layout. Use `--unobscured` for full
coverage, `min_visible=95` for a percentage or `point=840,320` to check one
global point against the frontmost window bounds. JSON uses
`"point":{"x":840,"y":320}`. Coverage checks fail on missing or inconsistent
native geometry and custom sockets. These are rectangle estimates.
Transparent panels can block a check. Confirm the actual UI and the
intended control in the app immediately before acting.

### Scripting with the CLI

Use `ssg api list` to discover the available operations and `ssg api describe`
to inspect the input schema for one operation. Both work offline. Pass a
single JSON object inline, from stdin with `-`, or from a file with `@path`.
Results and errors go to stdout as JSON.

```sh
ssg api list | jq -r '.operations[] | select(.readOnly) | .name'
ssg api describe tile
ssg api call space '{"focused":true}'
ssg api call tile '{"screen":2,"revision":123,"targets":["42@7","56@9"],"gap":10}' > desk.json
ssg api call apply @desk.json
```

The commands above only preview the layout. **`ssg api call apply` requires
`"dry_run":false` to commit.** Preserve the plan's revision and generations.
Direct `ssg apply FILE` commits by default. Use `--plan` to force a preview.
Similarly, `ssg api call summon` requires `"launch":true` to start an app,
while direct `ssg summon` can launch one by default.

The same operations are available through JSON. In `tile`, use
`"weights":[3,2]` and `"also":[{"screen":1,"targets":["78@3"]}]` for
additional displays. Pass the outputs of `save` and the corresponding
`apply` to `restore` as `before` and `after`. It previews by default.
Pass `dry_run=false` to commit. Preserve 64-bit identifiers when parsing.

Pass the `ref` from `space` to `window.focus`, `window.frame` or `wait`
in place of the numeric ID and generation. Filter `space` by the same
`ref` to verify placement. If a window was replaced, inspect the space
again before deciding what to do.

For a full example, [space.py](examples/space.py) selects unique
windows, checks a layout and verifies the resulting frames when given
`--apply`. It uses only the Python standard library.

```sh
python3 examples/space.py --screen 2 com.apple.Safari com.apple.Notes
# For an authorized temporary layout, add --apply --task review.
# Then use ssg restore review to preview the inverse.
```

For scripts, exit 2 indicates invalid input and exit 3 means the daemon
is unavailable. Other failures exit 1. Check `error.data.code` for request
errors such as `stale_revision`. On an incomplete apply, the result contains
`complete: false` and the individual changes instead of a request error.

### Automation

- `ssg capabilities` reports the daemon’s capabilities. `ssg sync` returns
  the reducer snapshot when the request is processed. Pending Accessibility
  operations may still finish later.
- `ssg windows` accepts `app`, `pid`, `space`, `id` and `focused` filters
  together. `ssg wait window ID`, `ssg wait absent ID` and `ssg wait focus ID`
  use subscriptions. The default timeout is 2 seconds. Pass `generation=N`
  from a window snapshot to follow just that lifetime. If macOS reuses the
  same ID, `wait absent` then succeeds for the old window and `wait focus`
  ignores the replacement. Omit the generation to match any window with that ID.
- `ssg subscribe [all|windows|focus|apps|screens] [--reconnect] [--json]`
  prints one JSON object per line. `channel=windows` also works. Replace
  cached data on a snapshot. Each connection starts at sequence 0.
  Window deltas contain `upsert`, `removed` and optionally `order`. Other
  changed channels replace their previous value.
  Reconnect for a fresh snapshot after a sequence gap or a slow-reader
  disconnect. With `--reconnect` the CLI can also wait for the daemon to start.

### Editor support

[src/config/lua/meta/ssg.lua](src/config/lua/meta/ssg.lua) describes the
`ssg` API for lua-language-server, and `ssg.tile` carries its own types, so an
editor completes and checks your config: a misspelled method, hook or field
is flagged as you type. Point the server at them with a `.luarc.json` beside
`init.lua`:

```json
{
  "runtime.version": "Lua 5.4",
  "workspace.library": ["/opt/homebrew/share/ssg/lua"]
}
```

That is where Homebrew puts them on Apple silicon; elsewhere it is
`/usr/local/share/ssg/lua` (Homebrew on Intel), `~/.local/share/ssg/share/ssg/lua`
(the script), `~/.nix-profile/share/ssg/lua` (Nix), or `src/config/lua` in a
checkout.

## Permissions

SSG needs Accessibility to move windows and respond to shortcuts. The login
service shows one setup window when it needs access. If macOS doesn't prompt
after **Allow Access**, choose **Open System Settings**. Reopen a dismissed
window with **Set Up Accessibility…** in the SSG menu or run
`ssg service restart`. A service started with `--no-prompt` skips automatic
setup until the next `ssg service start` without that flag.

**Missing or duplicate entries?** Choose that link in setup, then **Show in
Finder** to locate the running copy. In System Settings → Privacy & Security →
Accessibility, enable that copy or use **+** to add it. Remove only old copies
you recognize with **−**. SSG never resets your permissions.

Run `ssg doctor` to check who owns the grant. A foreground `ssg daemon` can
inherit its terminal's access. Use `ssg service start` for SSG's own grant.
If macOS disables the shortcut listener, SSG tries to re-enable it or
reconnects automatically. Doctor reports Secure Input separately. Shortcuts
remain unavailable while macOS hides key presses in a password field.

## Security

ssg holds Accessibility, so it can read keys and drive every app. Its socket
answers only your own user. Anything your config starts (Lua's `os.execute`,
`io.popen`) runs with ssg's Accessibility grant, so treat `init.lua` like your
shell profile: only you should be able to write it.

## Recording a bug

```sh
ssg service start --record ~/Library/Logs/ssg-events.jsonl
```

restarts ssg so that it writes every event its reducer sees to that file,
readable only by you, at most 256 MiB. `ssg service start` alone stops recording. When ssg restarts, after a crash or an update, the
recording so far moves to `FILE.prev` and a new one starts. `ssg replay FILE`
runs it through the same reducer and checks ssg's invariants after every
event; `--trace` lists each event and what it caused.

A recording holds the running apps (bundle ids and paths), window ids and
frames, screens, the config's path and any error loading it, commands and
their parameters, bound key presses and click times. The recorder blanks
window title fields and pointer coordinates and redacts `store.set` values,
including values supplied by Lua and key bindings. Store keys, other command
parameters and error messages can contain text supplied by your config.

## Development

```sh
nix develop                     # or direnv; the shell works on macOS and Linux
cmake --preset release && cmake --build --preset release
just test asan                  # build a preset and run its tests (debug, release, asan, tsan)
just lint                       # formatting, the Lua checked by its language server, shell, workflows
just tidy                       # clang-tidy, every source at once
just format                     # format the C++, shell and Nix in place
examples/ui-demo/build.sh --test  # check native controls and simulated drag geometry on macOS
examples/ui-demo/build.sh         # build the standalone settings demo in build/preview
```

The settings demo uses sample windows and simulated permission states.
It never starts the daemon or writes to your SSG configuration.

CI ([.github/workflows/ci.yml](.github/workflows/ci.yml)) runs these same
tasks, every job at once: lint, clang-tidy, the release, asan and tsan presets on
macOS, debug and asan on Linux, and a minute of each fuzzer.
[docs/releasing.md](docs/releasing.md) says how to make a release.

On Linux, `-DSSG_FUZZ=ON` adds two libFuzzer targets: `ssg_proto_fuzz` for the
request and reply parsers, and `ssg_reduce_fuzz`, which drives the reducer
with event sequences and checks its invariants after every step.

Builds on Linux produce the client and run every test. The daemon is macOS only.

### Measuring performance

Run the in-process benchmark in a release build. It uses synthetic desktops
and the example Lua config. It never connects to the daemon or moves real windows.

```sh
cmake --preset release
cmake --build --preset release --target ssg_benchmark
build/release/ssg_benchmark
```

Each row gives the workload, median nanoseconds per operation over nine
batches after warmup, and a count of effects, commands or bytes. Listings
produce no effects and end where they started, so their count includes 100
intermediate states checked before timing. Each check verifies the app's
window order and which windows are on another Desktop.

Lower times are better. Compare repeated runs on the same machine with
matching workloads and counts. Compare state output size as well as
latency when its schema changes.

The event streams have 36 and 400 windows. The other rows measure an app
listing, a state reply, a JSON-RPC round trip in memory, a mark or jump key,
a tiling key, a checked 32-window arrangement with simulated readbacks and
exact focus confirmation, a 32-window BSP open/close burst and a replayed event.
The burst checks for 32 frame commands and one save on open, then a
single save on close. Each event includes the invariant check.
Socket and macOS Accessibility latency are outside these timings.

Run `build/release/ssg_benchmark --scale` to exercise larger layouts and
a full Lua queue. The timing rows use the same units as above.

| Row | Second column | Third column |
|---|---|---|
| `arrange256` | Time for 256 frames and focus, including reverse-order readbacks | Effects |
| `events1024` | Time per event on a 1,024-window desktop | Effects |
| `arrange1024` | Time for the same 256-frame plan on a 1,024-window desktop | Effects |
| `snapshot16` | Time to capture and release 16 Lua snapshots | Snapshots |
| `lua_bytes` | Live Lua heap in bytes after 32 edits to a 128-window BSP layout | Extra bytes compared with history disabled |
| `store_bytes` | Distinct saved string bytes across the daemon state and queued snapshots | Snapshots held |

The heap test forces collection only in the benchmark. The snapshot test
holds four 64 KiB values constant. Both memory rows measure specific data
within the process and exclude allocator overhead.

### Layout

```
include/ssg/ssg.hpp   libssg's interface: ssg::run, all the binary calls
bench/                in-process performance workloads
src/main.cpp          the binary: hands its arguments to libssg
src/core/             state, events, effects and the pure reducer (no OS calls)
src/proto/            JSON-RPC: requests to commands, results to JSON
src/record/           recordings of the reducer's events, for `ssg replay`
src/ipc/              the unix socket server and client
src/config/           the Lua config, and lua/ssg/tile.lua: the layouts, built in
src/platform/         macOS: keyboard event tap, NSWorkspace, SkyLight
src/daemon/           runs the reducer and performs its effects
src/cli/              the command line, its output, `ssg bench` and `ssg replay`
third_party/lua/      Lua 5.4, compiled as C++
packaging/            what makes the binary a signed app bundle
nix/                  the dev shells, the Nix package and the Home Manager module
```

Each module keeps its tests beside its code (`*_test.cpp`) and has its own
`CMakeLists.txt`. [docs/design.md](docs/design.md) explains how they fit.

### Running your build as your window manager

`scripts/ssg-mode` runs the dev build under launchd and keeps it up to date. It
and `ssg service` manage the same launchd job, so the last one used wins.

```sh
ssg-mode on        # build, install to ~/.local/bin/ssg (signed), run under launchd
ssg-mode update    # after changing the code: rebuild, check the config loads, restart
ssg-mode status    # whether ssg runs, plus ssg doctor
ssg-mode log       # follow ~/Library/Logs/ssg.log
ssg-mode off       # stop ssg
ssg-mode record [FILE | off]   # restart, recording every event (see below)
```

The first `ssg-mode on` copies [examples/init.lua](examples/init.lua) to
`~/.config/ssg/init.lua` if you have no config yet. The CLI links to
`~/.local/share/ssg/libexec/ssg.app`. Moving from the old standalone binary
may require a one-time grant. Rebuilds use your development certificate.
Ad hoc builds without a certificate can require access again.
`ssg-mode update` loads your
config with the new build before restarting, and stops if it does not load,
so an update never leaves you without keys. Methods that were removed say
what replaced them: `mark.set` and `mark.jump` are a few lines of Lua now.

## License

[MIT](LICENSE). The libraries ssg is built with are MIT too; see
[packaging/THIRD_PARTY_LICENSES](packaging/THIRD_PARTY_LICENSES).
