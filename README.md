# ssg

A fast, headless, keyboard-driven window manager for macOS, scriptable from Lua,
the shell and agents. It works with System Integrity Protection on.

v0.1 handles switching apps: summon an app by key and return to the previous
one. Keys can also run Lua functions, built from small primitives, so features
such as marks live in your config. Tiling and layers come next; see
[docs/design.md](docs/design.md).

## Build

```sh
nix develop                     # or direnv; the shell works on macOS and Linux
cmake --preset release && cmake --build --preset release
ctest --preset asan             # after building the asan preset (tsan works the same)
```

On Linux, `-DSSG_FUZZ=ON` adds `ssg_proto_fuzz`, a libFuzzer target for the
request and reply parsers.

Builds on Linux produce the client and run every test. The daemon is macOS only.

## Layout

```
include/ssg/ssg.hpp   libssg's interface: ssg::run, all the binary calls
src/main.cpp          the binary: hands its arguments to libssg
src/core/             state, events, effects and the pure reducer (no OS calls)
src/proto/            JSON-RPC: requests to commands, results to JSON
src/ipc/              the unix socket server and client
src/config/           the Lua config
src/platform/         macOS: keyboard event tap, NSWorkspace, SkyLight
src/daemon/           runs the reducer and performs its effects
src/cli/              the command line, its output and `ssg bench`
third_party/lua/      Lua 5.4, compiled as C++
```

Each module keeps its tests beside its code (`*_test.cpp`) and has its own
`CMakeLists.txt`. [docs/design.md](docs/design.md) explains how they fit.

## Use

```sh
ssg daemon                      # runs in the foreground; Ctrl-C stops it
ssg doctor                      # permissions, event tap, config
ssg summon md.obsidian          # md.obsidian in front in 3.9 ms (via activate)
ssg focus.previous
ssg state                       # everything ssg knows, as JSON
ssg reload                      # after editing the config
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
ssg.bind("alt-q", "focus.previous")

-- A key can run a Lua function. This one is a mark: alt-shift-m remembers
-- the front app and alt-' brings it back.
local mark
ssg.bind("alt-shift-m", function() mark = ssg.front() end)
ssg.bind("alt-quote", function()
  if mark then ssg.summon(mark) end
end)
```

| Lua | |
|---|---|
| `ssg.bind(chord, method [, params])` | bind a key to a command, such as `"summon"` |
| `ssg.bind(chord, function)` | bind a key to a Lua function |
| `ssg.front()` | the front app as `{ bundle_id, path, pid }`, or nil |
| `ssg.apps()` | the running apps, most recently active first |
| `ssg.summon(app)` | bring an app forward: a bundle id, or a table from `front()`/`apps()` |
| `ssg.windows()` | windows on screen: `{ id, pid, app, title, frame, standard, minimized, fullscreen, focused }` |
| `ssg.focused()` | the front app's focused window, or nil |
| `ssg.screens()` | displays: `{ id, name, frame, visible }`, the main one first |

Functions read apps, windows and screens as they were when the key was
pressed. Frames are in points from the top left of the main display. Lua state, such
as a mark, lasts until the config reloads.

## Permissions

The daemon needs Accessibility, for its keyboard event tap. Started from a
terminal, it runs on the terminal's grant, and `ssg doctor` says which app's.
Started by launchd, it needs a grant of its own. macOS ties that grant to the
binary, so after a rebuild to a new path, macOS asks again.

## Security

ssg holds Accessibility, so it can read keys and drive every app. Its socket
answers only your own user. Anything your config starts (Lua's `os.execute`,
`io.popen`) runs with ssg's Accessibility grant, so treat `init.lua` like your
shell profile: only you should be able to write it.

## Trying it in place of skhd's app keys

`scripts/ssg-mode` hands the app keys (summon, previous app, a mark) between skhd
and the dev build. It needs an skhdrc that loads those keys from
`~/.config/skhd/apps` (`.load "apps"`).

```sh
ssg-mode on        # build, install to ~/.local/bin/ssg (signed), run under launchd, take the keys
ssg-mode update    # after changing the code: rebuild and restart
ssg-mode status    # who has the keys, plus ssg doctor
ssg-mode log       # follow ~/Library/Logs/ssg.log
ssg-mode off       # stop ssg; skhd has the keys again
```

The first `ssg-mode on` copies [examples/init.lua](examples/init.lua) to
`~/.config/ssg/init.lua` if you have no config yet, and opens the Accessibility
settings for you to turn ssg on. ssg is signed with your development
certificate, so the grant survives rebuilds.

## License

[MIT](LICENSE). Lua is MIT too; see [third_party/lua/LICENSE](third_party/lua/LICENSE).
