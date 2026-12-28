# ssg

A fast, headless, keyboard-driven window manager for macOS, scriptable from Lua,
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

Turn on **ssg** in the Accessibility settings that open. Press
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

macOS keeps the Accessibility permission across updates. To remove ssg, run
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
gh attestation verify ssg-v0.1.1-macos-universal.tar.gz --repo phongndo/ssg
```

ssg is signed, but not notarized by Apple. The installs above are not affected; if
you download the archive in a browser, macOS refuses to open it until you run
`xattr -dr com.apple.quarantine` on the folder.

## Use

```sh
ssg service start               # runs ssg now and at login; also stop, restart, status and log
ssg doctor                      # permissions, event tap, config
ssg summon md.obsidian          # md.obsidian in front in 3.9 ms (via activate)
ssg summon com.spotify.client   # closed to the background? reopened, as the Dock does
ssg summon md.obsidian launch=false   # only if it is already running
ssg focus.previous
ssg window.frame 4242 x=10 y=40 w=800 h=600   # window 4242 at 10,40 800x600 in 8.2 ms (via set)
ssg window.focus 4242
ssg state                       # everything ssg knows, as JSON; window ids are here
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
| `ssg.on("window.state", function)` | call `function(window)` when it is minimized or restored, enters or leaves full screen, changes Desktop, or its app hides or shows |
| `ssg.on("screen.changed", function)` | call `function()` when the list returned by `ssg.screens()` changes |
| `ssg.front()` | the front app as `{ bundle_id, path, pid }`, or nil |
| `ssg.apps()` | the running apps, most recently active first |
| `ssg.summon(app)` | bring an app forward: a bundle id, or a table from `front()`/`apps()` |
| `ssg.run(method [, params])` | run any command a key can, such as `"window.frame"` or `"window.focus"` |
| `ssg.windows()` | windows on screen: `{ id, pid, app, title, frame, home, space, standard, minimized, fullscreen, focused, hidden }`; `home` is where ssg last put the window, `space` its Desktop |
| `ssg.focused()` | the front app's focused window, or nil |
| `ssg.screens()` | displays: `{ id, name, frame, visible, space }`, the main one first; `space` is the Desktop it shows |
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
| `stack` | each window that opens fills the screen; one you drag or resize goes back when you let go, as with yabai |
| `bsp` | each window gets a tile: a new one splits a tile in two, the largest unless focus hasn't moved yet |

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

On macOS 27, closing an app during Mission Control can leave space reserved
for a hidden Dock. If the bottom Dock is set to auto-hide and the space
persists, ssg briefly shows its own Dock icon to refresh the usable area.
`ssg.tile` restores shortened windows when the space returns. Your Dock
preferences stay unchanged.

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

ssg needs Accessibility, for its keyboard event tap and to move windows. Under
`ssg service` it has a grant of its own, which macOS ties to ssg's bundle id and
signing certificate, so updates keep it. Run as `ssg daemon` in a terminal, it uses
the terminal's grant instead; `ssg doctor` says which app's.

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
```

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
matching counts. For an overall speedup, take the geometric mean of the
eight ratios of old to new median times.

The event streams have 36 and 400 windows. The other rows measure an app
listing, a state reply, a JSON-RPC round trip in memory, a mark or jump key,
a tiling key and a replayed event. Each event includes the invariant check.
Socket and macOS Accessibility latency are outside these timings.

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
`~/.config/ssg/init.lua` if you have no config yet, and opens the Accessibility
settings for you to turn ssg on. ssg is signed with your development
certificate, so the grant survives rebuilds. `ssg-mode update` loads your
config with the new build before restarting, and stops if it does not load,
so an update never leaves you without keys. Methods that were removed say
what replaced them: `mark.set` and `mark.jump` are a few lines of Lua now.

## License

[MIT](LICENSE). The libraries ssg is built with are MIT too; see
[packaging/THIRD_PARTY_LICENSES](packaging/THIRD_PARTY_LICENSES).
