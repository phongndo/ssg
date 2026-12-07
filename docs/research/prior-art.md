# Prior art: what ssg can learn from other window managers

**Question.** What do other window managers and compositors do well and badly, and what do developers like and dislike about them? What should change in ssg's design as a result? ssg is a native-macOS, headless, power-user window manager. It uses native Spaces and layers, and exposes Lua, CLI, JSON-RPC and MCP.

**Researched:** 2026-12-06.

**Scope:**
- **macOS:** yabai and skhd, AeroSpace, Amethyst, Hammerspoon, Phoenix, Slate, Rectangle, Loop, Stage Manager, macOS native tiling.
- **Linux:** i3 and sway, dwm, xmonad, bspwm and sxhkd, awesome, river, niri, Hyprland, PaperWM, KWin scripts (Bismuth, Polonium), GNOME tiling extensions.
- **Windows:** komorebi, GlazeWM, FancyZones.
- **Wayland's architecture**, as a contrast.

**Method.** Four research passes read primary sources: official docs, source code, issue trackers sorted by 👍 reactions, maintainers' posts, Hacker News threads and LWN.

**How to read this report:**
- "+N" means 👍 reactions on a GitHub issue; "N reactions" means all reaction types combined.
- HN figures are story points; HN doesn't expose comment scores.
- Statements marked *(inference)* are conclusions drawn from the sources, not facts the sources state.
- Developer likes and dislikes are opinions, and I've kept only themes that recur across sources.

## 1. Findings

### 1.1 Users switch window managers over reliability, not features
The complaints that make people leave are about state going wrong:
- **yabai:** "regularly just lose track of windows altogether" ([HN](https://news.ycombinator.com/item?id=38474562)).
- **AeroSpace:** "quite flaky" ([HN](https://news.ycombinator.com/item?id=40598201)), and windows jump to the focused workspace when the CPU is under load ([#1216](https://github.com/nikitabobko/AeroSpace/issues/1216)).
- **Amethyst:** "loses track of all windows… esp after monitor (dis)connection" ([HN](https://news.ycombinator.com/item?id=38475200)).
- **Hyprland:** "alpha-level quality" ([HN](https://news.ycombinator.com/item?id=44855051)).

The known causes:
- **macOS drops and reorders Accessibility (AX) events.** AeroSpace re-checks the whole world on every event because of this ([#131](https://github.com/nikitabobko/AeroSpace/issues/131)). On Sequoia, third-party Accessibility apps can stop destroy notifications from arriving at all ([#445](https://github.com/nikitabobko/AeroSpace/issues/445)).
- **A slow reply gets mistaken for "window gone"** ([AeroSpace #1216](https://github.com/nikitabobko/AeroSpace/issues/1216)).
- **Mutable, doubly-linked trees crash.** AeroSpace plans an immutable rewrite to fix stability and to enable undo ([#1215](https://github.com/nikitabobko/AeroSpace/issues/1215)).
- **Display changes:**
  - FancyZones doesn't restore windows when a monitor reconnects ([#261](https://github.com/microsoft/PowerToys/issues/261), +82).
  - komorebi users "usually have to restart" after docking or undocking ([HN](https://news.ycombinator.com/item?id=40781055)).
  - Rectangle doesn't remember window positions per display ([#127](https://github.com/rxhanson/Rectangle/issues/127)).
  - Pop Shell scatters windows to other workspaces after a monitor is unplugged ([#917](https://github.com/pop-os/shell/issues/917)).

### 1.2 Every tool built on unstable host internals pays for it with each OS release
- **yabai's scripting addition** (the code it injects into the Dock) needed fixes for macOS 26.2, 26.3, 26.4 and 26.6 ([CHANGELOG](https://github.com/asmvik/yabai/blob/master/CHANGELOG.md)).
- **macOS 27 has already broken several tools:**
  - yabai's Mission Control detection, because the Dock stopped sending the `AXExpose*` notifications ([#2851](https://github.com/asmvik/yabai/issues/2851)).
  - Hammerspoon's move-window-to-Space ([#3903](https://github.com/Hammerspoon/hammerspoon/issues/3903)).
- **Apple restricted moving windows between Spaces.** Phoenix deprecated its Space moves because "Apple has restricted the access" ([CHANGELOG](https://github.com/kasper/phoenix/blob/master/CHANGELOG.md)).
- **Amethyst lost its Space moves in macOS 14.5** ([#1643](https://github.com/ianyh/Amethyst/issues/1643), +75). Its maintainer: "Seemed like a matter of time before the private APIs got locked down."
- **The same pattern on Linux desktops:**
  - PaperWM broke on GNOME 40, 49 and 50 ([#376](https://github.com/paperwm/PaperWM/issues/376), [#1092](https://github.com/paperwm/PaperWM/issues/1092), [#1147](https://github.com/paperwm/PaperWM/issues/1147)).
  - Bismuth died with KDE Plasma 5.27 ([#471](https://github.com/Bismuth-Forge/bismuth/issues/471)), and Polonium was abandoned over Plasma 6.1 ([#195](https://github.com/zeroxoneafour/polonium/issues/195)).
  - System76 described its GNOME extensions as "tens of thousands of lines of monkey patches" that "break every GNOME Shell release" ([The Register](https://www.theregister.com/2021/11/08/system76_developing_new_linux_desktop/)).
- **Rectangle and Loop refuse private Space APIs** ([Rectangle README](https://github.com/rxhanson/Rectangle), [Loop #223](https://github.com/MrKai77/Loop/issues/223)).
- **komorebi refuses Windows' reverse-engineered virtual-desktop APIs** because they "frequently break with Windows updates" ([#505](https://github.com/LGUG2Z/komorebi/issues/505)). It still uses one undocumented call, `SetCloak`, to hide windows ([docs](https://lgug2z.github.io/komorebi/cli/window-hiding-behaviour.html)).

### 1.3 Controlling native Spaces with SIP on is more possible in 2026 than assumed, but fragile
yabai added three abilities that work without disabling SIP:
- **Switching Spaces**, by simulating a trackpad gesture (v7.1.19, [#2780](https://github.com/asmvik/yabai/issues/2780)).
- **Skipping the switch animation** on Cmd-Tab and Dock clicks ([#2781](https://github.com/asmvik/yabai/issues/2781)).
- **Moving windows between Spaces**, through `SLSBridgedMoveWindowsToManagedSpaceOperation` (v7.1.25). Verified on macOS 26.4 ([#2788](https://github.com/asmvik/yabai/issues/2788)).

Amethyst has a different route: it fakes a title-bar drag while pressing the system "Switch to Desktop N" shortcut ([#1676](https://github.com/ianyh/Amethyst/issues/1676)). It fails with some apps, such as Slack, and with Kitty on macOS 27 ([#1920](https://github.com/ianyh/Amethyst/issues/1920)).

With SIP on, switching Spaces quickly can leave the desktop black for seconds ([#2823](https://github.com/asmvik/yabai/issues/2823)). Nobody has verified the gesture and window-move techniques on macOS 27.

### 1.4 Stacks, tabs and native tabs are the biggest unmet demand
- **Requests for stacks or tabbed layouts:**
  - GlazeWM [#301](https://github.com/glzr-io/glazewm/issues/301) (+94) and [#1005](https://github.com/glzr-io/glazewm/issues/1005) (+56).
  - bspwm [#970](https://github.com/baskerville/bspwm/issues/970).
  - FancyZones window grouping [#16018](https://github.com/microsoft/PowerToys/issues/16018) (+77).
- **macOS native window tabs** are the top unresolved complaint for both main macOS tilers:
  - yabai [#68](https://github.com/asmvik/yabai/issues/68).
  - AeroSpace [#68](https://github.com/nikitabobko/AeroSpace/issues/68) (+72), whose experimental support is still buggy ([#2428](https://github.com/nikitabobko/AeroSpace/issues/2428)).

### 1.5 The most-wanted features, by reaction count
| Feature | Evidence |
|---|---|
| Sticky or pinned floating windows | niri [#932](https://github.com/niri-wm/niri/issues/932) +584; AeroSpace 107 reactions |
| Maximize within a tile or zone | FancyZones [#279](https://github.com/microsoft/PowerToys/issues/279) +337; i3 [#2107](https://github.com/i3/i3/issues/2107) +57 |
| A keyboard key for each zone, and directional focus | FancyZones [#492](https://github.com/microsoft/PowerToys/issues/492) +184, [#2303](https://github.com/microsoft/PowerToys/issues/2303) +62 |
| Scratchpad workspaces | niri [#845](https://github.com/niri-wm/niri/issues/845) +158 |
| Custom modifier keys (hyper, meh) | skhd [#1](https://github.com/asmvik/skhd/issues/1), 134 reactions |
| Dynamic layouts | AeroSpace #260, 123 reactions |
| Left and right modifiers treated separately | AeroSpace [#28](https://github.com/nikitabobko/AeroSpace/issues/28), 104 reactions |
| Remembering layouts across display changes | FancyZones #261 +82; komorebi [#989](https://github.com/LGUG2Z/komorebi/issues/989) |
| Moving windows between Spaces | Rectangle #215 +23, #85 +22; Amethyst #1643 +75 |

### 1.6 Hotkeys: a separate hotkey daemon is the weak link
- **The standalone hotkey daemons each have a known weakness:**
  - skhd runs a shell for every key press ([skhd #85](https://github.com/asmvik/skhd/issues/85)). With sxhkd, every bspwm key press also starts a new `bspc` process *(inference)*.
  - sxhkd can't bind keys per app; that's its most-requested feature ([#123](https://github.com/baskerville/sxhkd/issues/123)).
  - komorebi's whkd is the part users most often cite as flaky ([#956](https://github.com/LGUG2Z/komorebi/issues/956)).
- **Event taps have their own pitfalls:**
  - macOS disables a tap that times out, so skhd re-enables it ([skhd.c](https://github.com/asmvik/skhd/blob/master/src/skhd.c)).
  - Secure Input blocks taps entirely ([skhd README](https://github.com/asmvik/skhd)). AeroSpace added an indicator after users were confused ([#1486](https://github.com/nikitabobko/AeroSpace/issues/1486)).
  - Loop's tap has let a key press through to the app ([#1217](https://github.com/MrKai77/Loop/issues/1217)) and locked up scrolling ([#1145](https://github.com/MrKai77/Loop/issues/1145)).
- **The macOS 15.0 rule against Option-only hotkeys** was deliberate, and Apple lifted it in 15.2 ([Apple forums](https://developer.apple.com/forums/thread/763878)).
- **Event taps never go through `RegisterEventHotKey`** *(inference)*, so they were never subject to that rule.

### 1.7 IPC and scripting: what works
- **niri's event stream:**
  - It sends the complete state first, then updates, so "your state can never desync."
  - Whole collections are replaced at once: `WindowsChanged` replaces the full list, so a missing window means it closed.
  - Its compatibility rules: JSON fields are never renamed or removed; the human-readable output is not stable ([IPC.md](https://github.com/niri-wm/niri/blob/main/docs/wiki/IPC.md)).
- **i3's barrier.** `SEND_TICK` guarantees that a client which receives its own tick has seen every earlier event. i3 also has a documented policy for slow clients: buffer their events, then drop them after 10 seconds ([ipc.html](https://i3wm.org/docs/ipc.html)).
- **Events that carry data.** i3 events include the whole container. bspwm events carry only IDs, so the client must query again *(inference)*.
- **komorebi** returns full state as JSON, streams `{event, state}` lines, generates its JSON Schemas, and promises no breaking changes ([README](https://github.com/LGUG2Z/komorebi)).
- **GlazeWM** parses the CLI, IPC and keybindings with the same command parser ([ipc_server.rs](https://github.com/glzr-io/glazewm/blob/main/packages/wm/src/ipc_server.rs)).
- **bspwm** has a composable selector grammar, `[ref#]descriptor(.modifier)*`, with negation ([bspwm.1](https://github.com/baskerville/bspwm/blob/master/doc/bspwm.1.asciidoc)).
- **Mistakes to avoid:**
  - **Hyprland** handles its request socket synchronously, so a client that leaves a connection open freezes the whole compositor for up to 5 seconds ([IPC wiki](https://github.com/hyprwm/hyprland-wiki/blob/main/content/ipc/_index.md)). Its event schema grew through `v2` duplicates.
  - **i3** has a `,` versus `;` rule that silently drops the window criteria ([userguide](https://i3wm.org/docs/userguide.html#command_criteria)), and a byte order that depends on the machine ([ipc.html](https://i3wm.org/docs/ipc.html)).
  - **yabai and skhd** run a shell for every event or key press ([event_signal.c](https://github.com/asmvik/yabai/blob/master/src/event_signal.c)).
- **yabai's queries became fast** only once they stopped calling the Accessibility API and read from a local cache instead ([#2377](https://github.com/asmvik/yabai/issues/2377)).

### 1.8 Config: breaking changes cost trust
- **awesome** broke its config API from version 3.5 to 4.0 and told users to start again from the default config ([porting tips](https://github.com/awesomeWM/awesome/blob/master/docs/17-porting-tips.md)). It hasn't released since 2019 ([#3937](https://github.com/awesomeWM/awesome/issues/3937)).
- **Hyprland** overhauled its window-rule syntax in 0.53. It removed the old `.conf` format in 0.57, about six months after Lua config arrived. One user: "I left hyprland because my configuration kept breaking" ([HN](https://news.ycombinator.com/item?id=48982164)).
- **xmonad** users freeze their configs because upgrades break them ([HN](https://news.ycombinator.com/item?id=28794839)).
- **What works:**
  - **niri** keeps the old config when a reload has errors and shows a banner pointing to `niri validate` ([niri.rs](https://github.com/niri-wm/niri/blob/main/src/niri.rs)).
  - **Hyprland's Lua config has safety rails:**
    - each module runs in its own protected scope;
    - type errors are reported and execution continues;
    - **emergency bindings** are installed if the config fails before any binding is registered;
    - Lua callbacks have time limits;
    - LSP type stubs ship with it ([config docs](https://github.com/hyprwm/hyprland-wiki/blob/main/content/configuring/core/_index.md)).
  - **river and komorebi** make written promises not to break compatibility ([river](https://codeberg.org/river/river), [komorebi](https://github.com/LGUG2Z/komorebi)).

### 1.9 Model and feel
- **niri's written principles** are its main draw ([Design Principles](https://github.com/niri-wm/niri/blob/main/docs/wiki/Development:-Design-Principles.md)):
  - opening a window never resizes the existing ones;
  - the focused window never moves on its own;
  - actions apply immediately;
  - animations that are turned off cost nothing.

  One user: "zero mental energy on resizing a window" ([HN](https://news.ycombinator.com/item?id=45462722), 480 points).
- **Stage Manager's signature complaint** is being "whisked away to a new stage", plus no keyboard shortcuts and no scripting ([mjtsai roundup](https://mjtsai.com/blog/2022/10/25/stage-manager-in-macos-13-0), [MacStories](https://www.macstories.net/stories/macos-ventura-the-macstories-review/2/)).
- **Trees confuse people when they change on their own:**
  - i3's implicit containers, and its stacked or tabbed containers nested inside each other, confused users and once made it "unbearably slow" ([#3001](https://github.com/i3/i3/issues/3001)).
  - Hyprland's dwindle layout recomputes split directions as windows change, unless `preserve_split` is set ([dwindle](https://github.com/hyprwm/hyprland-wiki/blob/main/content/configuring/layouts/dwindle-layout.md)).
- **Hiding windows is risky; raising them is not:**
  - GlazeWM users lost hidden windows after a crash ([#79](https://github.com/glzr-io/glazewm/issues/79)).
  - komorebi keeps a list of hidden window handles so it can restore them ([README](https://github.com/LGUG2Z/komorebi)).
  - AeroSpace's off-screen hiding leaves a few pixels of each window visible and shrinks windows in Mission Control ([guide](https://nikitabobko.github.io/AeroSpace/guide)).
- **Hidden state piles up.** In scrolling or MRU models, forgotten windows accumulate ("~500 terms") ([HN](https://news.ycombinator.com/item?id=45462754)).
- **dwm, awesome and river users love tags**, which work like Gmail labels rather than folders ([HN](https://news.ycombinator.com/item?id=25443794)).
- **Users notice the visuals:**
  - komorebi's focus border is praised: "This is huge" ([HN](https://news.ycombinator.com/item?id=40781055)).
  - Margins on by default drew complaints in macOS ([HN](https://news.ycombinator.com/item?id=43249261)) and in FancyZones ([#21630](https://github.com/microsoft/PowerToys/issues/21630), +81).
  - Tahoe's rounded corners don't match on tiled windows ([HN](https://news.ycombinator.com/item?id=47320035)).
- **First runs matter.** komorebi "randomly selected and tiled 2 / 50 total windows" on one user's first launch ([HN](https://news.ycombinator.com/item?id=40780409)).

### 1.10 Performance techniques that worked
- **One worker per app.** AeroSpace 0.18 moved to one thread per application, so a hung app no longer freezes the WM ([#131](https://github.com/nikitabobko/AeroSpace/issues/131)).
- **Coalescing layout passes.** Amethyst runs about 7 full re-layouts when a single window closes ([PR #1924](https://github.com/ianyh/Amethyst/pull/1924)).
- **Avoiding unnecessary raises.** AeroSpace 0.20 stopped sending `AXRaiseAction` where it wasn't needed, because some apps (Godot) answer it slowly ([release notes](https://github.com/nikitabobko/AeroSpace/discussions/1817)).
- **Turning off `AXEnhancedUserInterface` before resizing.** When another app turns this on, Chrome animates resize requests, which was Rectangle's top issue ([#912](https://github.com/rxhanson/Rectangle/issues/912), +38). yabai does the same ([helpers.h](https://github.com/asmvik/yabai/blob/master/src/misc/helpers.h)).
- **Property tests.** niri tests its layout code by running random sequences of operations and checking its invariants afterwards ([tests.rs](https://github.com/niri-wm/niri/blob/main/src/layout/tests.rs)).

### 1.11 Why Wayland compositors don't flicker, and ssg can't match them
On Wayland, the compositor is the window manager. It asks every affected app to resize, waits for each to confirm (or for a timeout), then shows all the changes in one frame:
- sway waits up to 200 ms ([transaction.h](https://github.com/swaywm/sway/blob/master/include/sway/desktop/transaction.h)).
- niri waits up to 300 ms ([transaction.rs](https://github.com/niri-wm/niri/blob/main/src/utils/transaction.rs)).

ssg is an outside client of macOS's WindowServer, like an X11 WM. It moves windows one at a time through the Accessibility API and can't hold the screen until every window has redrawn *(inference)*. That's why "switch by raising, never resizing" is the right core rule. It also means ssg should only consider a window settled once its frame reads back as requested, with a deadline.

### 1.12 Trust and how long projects last
- **Licence changes cost trust.** komorebi relicensed three times. MIT changed to PolyForm in 2024, and work use now needs a paid licence ([komorebi-license](https://github.com/LGUG2Z/komorebi-license)). One user called the licence a "dealbreaker" ([HN](https://news.ycombinator.com/item?id=40781545)). Loop briefly made its settings framework sponsor-only ([#406](https://github.com/MrKai77/Loop/issues/406)).
- **Single-maintainer projects stall:**
  - yabai's maintainer posted "The future" ([#2684](https://github.com/asmvik/yabai/issues/2684), 424 reactions): "I have not been very active in this project for a long time."
  - PaperWM, Forge, Bismuth and Polonium all stalled or ended with their maintainers.
- **How the project is run affects adoption.** Hyprland closed about 1,300 issues at once ([news](https://hypr.land/news/issueChanges/)), and a widely discussed post called its community toxic ([post](https://drewdevault.com/2023/09/17/Hyprland-toxicity.html), 108 HN points).

## 2. Project by project: how each works, and what developers like and dislike

These are opinions from first-person sources. HN links point to individual comments.

### macOS
| Project | How it works | Developers like | Developers dislike |
|---|---|---|---|
| **yabai** + skhd | Native Spaces with a bsp, stack or float layout per Space. One event-loop thread. A `yabai -m` socket, plus signals that run a shell command. The scripting addition injected into the Dock needs SIP partly off, though some Space control now works with SIP on. Hotkeys come from skhd, a separate event-tap daemon that runs a shell for every key. | i3 on a Mac ([HN](https://news.ycombinator.com/item?id=38474645)); scripting "almost anything" with signals ([HN](https://news.ycombinator.com/item?id=38477064)); "fundamentally changed how I interact with computers" ([HN](https://news.ycombinator.com/item?id=38474670)) | Loses track of windows ([HN](https://news.ycombinator.com/item?id=38474562)); disabling SIP is a blocker at work ([HN](https://news.ycombinator.com/item?id=38474827)); maintainer largely inactive ([#2684](https://github.com/asmvik/yabai/issues/2684), 424 reactions); scripting addition breaks on point releases; skhd lacks custom modifiers ([#1](https://github.com/asmvik/skhd/issues/1), 134 reactions) and needed Accessibility re-granted after the Sequoia upgrade ([#371](https://github.com/asmvik/skhd/issues/371)) |
| **AeroSpace** | i3-like tree with tiles and accordion layouts, normalized. Emulates workspaces by moving windows off-screen to a corner. One private API, and SIP is never touched. Re-checks the whole world on every event. One thread per app since 0.18. TOML config; CLI over a socket; `subscribe` since 0.21. | Fast, no SIP, no animations ([HN](https://news.ycombinator.com/item?id=40602801)); "the move never fails" ([HN](https://news.ycombinator.com/item?id=40606667)); works out of the box ([HN](https://news.ycombinator.com/item?id=40602046)); one text config ([HN](https://news.ycombinator.com/item?id=40598581)) | "Quite flaky", "far from i3" ([HN](https://news.ycombinator.com/item?id=40598201)); keeps switching back to a workspace ([HN](https://news.ycombinator.com/item?id=40607201)); native tabs break layouts ([#68](https://github.com/nikitabobko/AeroSpace/issues/68), +72); chaotic first run on 3 displays ([HN](https://news.ycombinator.com/item?id=40599348)) |
| **Amethyst** | xmonad-style automatic layouts on native Spaces. Accessibility work runs on the main queue. Carbon hotkeys. JavaScript custom layouts (beta). | "Everything I missed from XMonad" without SIP ([HN](https://news.ycombinator.com/item?id=38475722)); more stable recently ([HN](https://news.ycombinator.com/item?id=40598937)) | "Sluggish and unreliable" ([HN](https://news.ycombinator.com/item?id=40606667)); loses windows after monitor changes ([HN](https://news.ycombinator.com/item?id=38475200)); moving windows to another Space broke in 14.5 ([#1643](https://github.com/ianyh/Amethyst/issues/1643), +75) |
| **Hammerspoon** | A Lua automation toolkit, not a WM. Single-threaded. Carbon hotkeys; an `hs` CLI. | "The glue that holds my Mac together" ([HN](https://news.ycombinator.com/item?id=47368692)); tiny configs ([HN](https://news.ycombinator.com/item?id=47368116)) | `hs.window.filter` is slow ([#3712](https://github.com/Hammerspoon/hammerspoon/issues/3712)); Space APIs keep breaking ([#3903](https://github.com/Hammerspoon/hammerspoon/issues/3903)); fights tiling WMs over keys ([HN](https://news.ycombinator.com/item?id=47368019)); sparse releases ([#3832](https://github.com/Hammerspoon/hammerspoon/issues/3832)) |
| **Phoenix** | A lightweight JavaScript-scripted window manager with Carbon hotkeys. Its Space moves are deprecated. | Thin: nothing sourced beyond the README | No CLI ([#215](https://github.com/kasper/phoenix/issues/215)); lost its JavaScript inspector ([#254](https://github.com/kasper/phoenix/issues/254), +12) |
| **Slate** | Archival; last commit 2013. Snap actions, layouts that switch per monitor setup, snapshots, window hints, JavaScript config ([repo](https://github.com/jigish/slate)). | No current sentiment found | No current sentiment found |
| **Rectangle** | Snap actions based on Spectacle. Carbon hotkeys through a MASShortcut fork. URL-scheme scripting. Detects macOS tiling settings and offers to resolve the conflict. | The default free choice ([HN](https://news.ycombinator.com/item?id=41573868)); responsive maintainer ([#1294](https://github.com/rxhanson/Rectangle/issues/1294)) | Can't move windows between Spaces ([#215](https://github.com/rxhanson/Rectangle/issues/215), +23); slow with Chrome ([#912](https://github.com/rxhanson/Rectangle/issues/912), +38); drag-snapping broke after a macOS update ([#1692](https://github.com/rxhanson/Rectangle/issues/1692), +13) |
| **Loop** | Hold a trigger key and pick from a radial menu, with a preview. Event taps; a CLI and URL scheme. | "Way more intuitive and visual" ([HN](https://news.ycombinator.com/item?id=40725458)); "a great improvement over Rectangle" ([HN](https://news.ycombinator.com/item?id=40717717)) | "A window resizing plugin, not a window manager" ([HN](https://news.ycombinator.com/item?id=40741252)); event-tap bugs ([#1217](https://github.com/MrKai77/Loop/issues/1217), [#1145](https://github.com/MrKai77/Loop/issues/1145)); a scare when part of it went sponsor-only ([#406](https://github.com/MrKai77/Loop/issues/406)) |
| **Stage Manager** | Window groups in the center, recent apps in a strip on the left. Depends on Spaces. No shortcuts or API. | Declutters; doesn't force a size or position ([mjtsai](https://mjtsai.com/blog/2022/10/25/stage-manager-in-macos-13-0)) | Laborious setup, no shortcuts ([MacStories](https://www.macstories.net/stories/macos-ventura-the-macstories-review/2/)); "whisked away to a new stage" ([mjtsai](https://mjtsai.com/blog/2022/10/25/stage-manager-in-macos-13-0)); motion and lag ([HN](https://news.ycombinator.com/item?id=33322651), [OSXDaily on macOS 27](https://osxdaily.com/2026/09/30/buggy-laggy-mission-control-spaces-stage-manager-in-macos-27-golden-gate-try-these-tips/)) |
| **macOS tiling** (15 and later) | Snapping only: edge drags, the green-button menu, Fn-Ctrl shortcuts. Settings live in `com.apple.WindowManager` ([Apple](https://support.apple.com/guide/mac-help/mchl9674d0b0/mac)). | Thin: none sourced | Fixed Fn shortcuts, and it gets in the way of third-party tools ([HN](https://news.ycombinator.com/item?id=41621065)); margins on by default ([HN](https://news.ycombinator.com/item?id=43249261)); mismatched corners on Tahoe ([HN](https://news.ycombinator.com/item?id=47320035)) |

### Linux and Wayland
| Project | How it works | Developers like | Developers dislike |
|---|---|---|---|
| **i3** | One tree with split, tabbed and stacked containers. Binary-framed IPC with GET_TREE, SUBSCRIBE and TICK. Window criteria for commands and rules. Restarts in place. | Tabbed mode keeps it "in the background" ([HN](https://news.ycombinator.com/item?id=25441025)); moving by position beats Alt-Tab ([HN](https://news.ycombinator.com/item?id=25443127)); same config on every machine ([HN](https://news.ycombinator.com/item?id=25442787)) | Gaps refused for years ([#3724](https://github.com/i3/i3/issues/3724), +471); confusing nested containers ([#3001](https://github.com/i3/i3/issues/3001)); no maximize ([#2107](https://github.com/i3/i3/issues/2107), +57) |
| **sway** | i3-compatible Wayland compositor. Extends i3's IPC. Atomic layout transactions. Feature-frozen. | Backwards compatibility with i3 ([HN](https://news.ycombinator.com/item?id=19360272)); "simplicity, stability, and efficiency" ([HN](https://news.ycombinator.com/item?id=19360001)) | Missing tray and mirroring ([#3799](https://github.com/swaywm/sway/issues/3799), +113); container concepts undocumented ([#7323](https://github.com/swaywm/sway/issues/7323)) |
| **dwm** | Tags stored as a bitmask: a window can have several, and a view can show several. Configured by editing `config.h` and recompiling. About 350 patches. | About 2,000 lines you can read in an hour ([HN](https://news.ycombinator.com/item?id=31701557)); tags work like Gmail labels ([HN](https://news.ycombinator.com/item?id=25443794)) | Patch conflicts ([HN](https://news.ycombinator.com/item?id=4356928)); no IPC in stock dwm |
| **xmonad** | Layouts are typed, composable Haskell values. Small core, large contrib library. | Its layouts ([HN](https://news.ycombinator.com/item?id=28795212)); config-as-code power ([HN](https://news.ycombinator.com/item?id=28794493)) | Config has to be Haskell ([HN](https://news.ycombinator.com/item?id=28795212)); upgrades break configs ([HN](https://news.ycombinator.com/item?id=28794839)); no Wayland ([#193](https://github.com/xmonad/xmonad/issues/193)) |
| **bspwm** + sxhkd | A strict binary tree; everything is a `bspc` socket call. A composable selector grammar. Text events carrying IDs. Hotkeys come from sxhkd. | Script it in any language ([HN](https://news.ycombinator.com/item?id=25442662)); JSON state for scripts ([HN](https://news.ycombinator.com/item?id=25446875)); "rock-solid" ([HN](https://news.ycombinator.com/item?id=31984426)) | No Wayland ([#199](https://github.com/baskerville/bspwm/issues/199), +106); no tabs ([#970](https://github.com/baskerville/bspwm/issues/970), +27); sxhkd can't bind per app ([#123](https://github.com/baskerville/sxhkd/issues/123), +19) |
| **awesome** | Tags plus a Lua program, configured through signals. D-Bus IPC that runs arbitrary Lua. | Fast and flexible ([HN](https://news.ycombinator.com/item?id=13258707)) | API break from 3.5 to 4.0; no release since 2019 ([#3937](https://github.com/awesomeWM/awesome/issues/3937)); Lua itself ([HN](https://news.ycombinator.com/item?id=13259009)) |
| **river** | Since 0.4 the WM is a separate process speaking a stable protocol, and state changes apply atomically. Earlier versions used external layout generators. | Makes Wayland feel worthwhile ([HN](https://news.ycombinator.com/item?id=47390865)); easy to write your own WM ([HN](https://news.ycombinator.com/item?id=47389972)) | The 0.4 break forced a fork ([river-classic](https://codeberg.org/river/river-classic)); tags are per output ([#357](https://codeberg.org/river/river/issues/357)) |
| **niri** | Scrolling columns. Written design principles. KDL config with live reload and validation. IPC events start with a full snapshot, then diffs. Property-tested layout code. | No resizing to think about ([HN](https://news.ycombinator.com/item?id=45462722)); workspaces as topics ([HN](https://news.ycombinator.com/item?id=45462034)); stable, little configuration needed ([LWN](https://lwn.net/Articles/1025866/)) | Windows pile up off-screen ([HN](https://news.ycombinator.com/item?id=45462754)); half-visible windows at the edge are unsettling ([HN](https://news.ycombinator.com/item?id=43343649)); no sticky floats ([#932](https://github.com/niri-wm/niri/issues/932), +584); maintainer overloaded ([HN](https://news.ycombinator.com/item?id=45462903)) |
| **Hyprland** | Dwindle, master and scrolling layouts. Lua config (the old format was removed in 0.57). A synchronous request socket plus a text event socket. In-process C++ plugins. | Customization and performance ([HN](https://news.ycombinator.com/item?id=44855458)); plugins ([HN](https://news.ycombinator.com/item?id=44855479)) | "Alpha-level quality" ([HN](https://news.ycombinator.com/item?id=44855051)); config kept breaking ([HN](https://news.ycombinator.com/item?id=48982164)); plugin version mismatches ([#175](https://github.com/hyprwm/hyprland-plugins/issues/175)); community reputation ([post](https://drewdevault.com/2023/09/17/Hyprland-toxicity.html)) |
| **PaperWM** | A GNOME Shell extension doing scrolling tiling; the origin of niri's model. | The paradigm itself ([#227](https://github.com/paperwm/PaperWM/issues/227), +20) | Breaks with GNOME releases ([#376](https://github.com/paperwm/PaperWM/issues/376), +60; [#1092](https://github.com/paperwm/PaperWM/issues/1092), +25) |
| **KWin scripts** (Bismuth, Polonium) | JavaScript tiling scripts inside KDE's window manager. Bismuth is archived. | Bismuth was "the killer feature" ([discuss.kde.org](https://discuss.kde.org/t/replacement-for-bismuth/16108)) | Died with Plasma 5.27 and 6.1 ([#471](https://github.com/Bismuth-Forge/bismuth/issues/471), [#195](https://github.com/zeroxoneafour/polonium/issues/195)) |
| **GNOME extensions** (Pop Shell, Forge) | Monkey-patch GNOME Shell at runtime. | Thin: per-monitor workspaces were the top request ([#823](https://github.com/pop-os/shell/issues/823), +125) | Windows scattered after unplugging a monitor ([#917](https://github.com/pop-os/shell/issues/917), +26); unresponsive on Wayland ([#166](https://github.com/pop-os/shell/issues/166), +62) |

### Windows
| Project | How it works | Developers like | Developers dislike |
|---|---|---|---|
| **komorebi** | A daemon plus the `komorebic` CLI, with hotkeys from a separate daemon (whkd or AutoHotkey). Containers stack windows. Full-state JSON, generated JSON Schemas, a no-break promise. | "Performs very well; no animations", and the focus border: "This is huge" ([HN](https://news.ycombinator.com/item?id=40781055)); "just works" ([HN](https://news.ycombinator.com/item?id=41547053)) | whkd is flaky ([#956](https://github.com/LGUG2Z/komorebi/issues/956)); restarts after docking ([HN](https://news.ycombinator.com/item?id=40781055)); the licence ([HN](https://news.ycombinator.com/item?id=40781545)) |
| **GlazeWM** | i3-style tree. In-process hotkeys from YAML. WebSocket IPC that reuses the CLI's parser. Rewritten in Rust for v3; on macOS since 3.10, hiding windows in a screen corner. | i3-style on Windows ([HN](https://news.ycombinator.com/item?id=41550318)); otherwise thin | No stacks or tabs ([#301](https://github.com/glzr-io/glazewm/issues/301), +94); glitches ([HN](https://news.ycombinator.com/item?id=41547053)); windows lost after a crash ([#79](https://github.com/glzr-io/glazewm/issues/79), +14) |
| **FancyZones** | Zones the user draws, then snaps windows into. Layouts stored as JSON; a CLI. | Approachable and made by Microsoft ([HN](https://news.ycombinator.com/item?id=33168942)) | Static, not tiling ([#2694](https://github.com/microsoft/PowerToys/issues/2694), +248); no maximize within a zone ([#279](https://github.com/microsoft/PowerToys/issues/279), +337); weak keyboard control ([#492](https://github.com/microsoft/PowerToys/issues/492), +184); windows not restored when a monitor reconnects ([#261](https://github.com/microsoft/PowerToys/issues/261), +82) |

## 3. What changes for ssg

Items marked **new** are additions to the design; items marked **confirmed** are choices the evidence supports.

1. **New: separate "slow" from "gone."** If a per-app Accessibility call times out, the window becomes `stale` and is never treated as destroyed (§1.1).
2. **New: re-check state when something happens, not on a timer.** ssg should:
   - verify an app's windows when that app sends an event;
   - subscribe to SkyLight's window-destroy notifications;
   - re-check the affected app after wake, display changes and Space changes.

   This keeps zero polling while covering events macOS drops (§1.1).
3. **Confirmed: keep the core state immutable,** answer queries and `explain` from the cached model, coalesce layout passes per display, and use one queue per app (§1.1, §1.7, §1.10).
4. **New: a capability layer for private APIs.**
   - Wrap each private API in one version-aware probe.
   - Report all of them in `ssg doctor`.
   - When one is missing, turn the feature off; never crash.
   - Test the probes on every macOS beta (§1.2).
5. **Open decision: should ssg drive Spaces itself with SIP on?** The standing plan is that macOS owns Spaces and ssg follows them (switching through the native ctrl-N shortcut). With SIP on, yabai 7.1.19–7.1.25 can now switch Spaces, skip the switch animation and move windows between Spaces (§1.3). The machine this report was written on runs yabai 7.1.25 with `skip_window_focus_animation on`.

   **For it:** fewer animations, and moving windows between Spaces, which is one of the most-requested features.

   **Against it:**
   - The techniques are a simulated trackpad gesture and a private SkyLight call.
   - Switching quickly with SIP on can leave the desktop black for seconds ([#2823](https://github.com/asmvik/yabai/issues/2823)).
   - Neither technique is verified on macOS 27.

   If adopted, both should be capabilities that ssg probes for and can turn off, following item 4.
6. **New: stacks recognize macOS native tab groups.** A native tab group is one window to the layout, never one per tab (§1.4).
7. **New: features scoped from the demand table:**
   - pinned floating windows (on every layer within a Space);
   - zoom within a layer;
   - scratchpads;
   - left and right modifiers;
   - custom modifiers (hyper, meh);
   - layouts remembered per display, keyed by stable display ID;
   - directional focus between tiles (§1.5).
8. **New: harden hotkeys.**
   - Re-enable the event tap when macOS disables it for a timeout.
   - Detect and report Secure Input.
   - Keep the tap callback trivial.
   - Always swallow keys that match a binding (§1.6).
9. **New: IPC rules for v1:**
   - each subscription starts with a full snapshot, then sends diffs;
   - every event carries a sequence number;
   - every event carries the changed node;
   - a `sync` barrier command;
   - a written policy for slow clients (bounded queue, then a "resync" marker);
   - generated JSON Schemas;
   - JSON compatibility rules (never rename or remove fields);
   - one grammar shared by the CLI, Lua, `apply` and rules;
   - a selector grammar with negation and history (`last`, `older`);
   - no request may block the hotkey or layout thread (§1.7).
10. **New: config safety rails:**
    - a reload that fails keeps the running config and shows a native notification;
    - `ssg config check`;
    - emergency bindings;
    - each Lua callback has a time limit, which is critical because hotkeys run in-process;
    - the Lua API is versioned, with deprecation warnings and a migration tool;
    - LuaLS type stubs (§1.8).
11. **New: written invariants, checked by property tests.**
    - No window is resized or moved unless you asked for it, either with a key or through a rule you wrote. A new window opens as its own layer and never squeezes existing tiles.
    - The focused window never moves on its own.
    - ssg never moves you somewhere you didn't ask to go.
    - Actions apply immediately.

    Check them with property tests (RapidCheck), as niri does (§1.9, §1.10).
12. **Confirmed: raise-only layer switching.** It avoids the lost-window failures of hiding windows. If ssg ever parks windows, keep a restore list (§1.9, §1.11).
13. **New: keep the tree regular.** Remove single-child splits, store split directions explicitly, and let `explain` show why a window is where it is (§1.9).
14. **New: deal with stale windows.** Add `ssg list` and a way to see stale layers and stacks (§1.9).
15. **New: a polished first run.**
    - Manage only standard windows by default.
    - Read macOS's own tiling settings (`com.apple.WindowManager`) and offer to resolve the conflict, as Rectangle does.
    - Match macOS 27's corner radius in the border.
    - Treat gaps as a setting the user picks deliberately (§1.9).
16. **New: project hygiene.**
    - Choose the licence now and never change it. Your other projects use MIT.
    - Publish a security-model page covering socket permissions and MCP access.
    - Document the private-API layer so someone other than you could maintain it (§1.12).
17. **Confirmed: no in-process native plugins.** Extend only through Lua and IPC. Hyprland's plugin system is an ongoing stability and trust cost ([docs](https://github.com/hyprwm/hyprland-wiki/blob/main/content/hyprland-plugins/development/advanced.md)).

## 4. Limitations
- **No Reddit.** Every attempt to fetch Reddit was blocked, so developer sentiment comes from Hacker News, GitHub, LWN and blogs.
- **No HN comment scores.** Hacker News doesn't expose them; only story points are given.
- **No benchmarks.** I found no performance measurements (latency, CPU) for any project. "Fast" claims are anecdotal.
- **Unverified on macOS 27:**
  - yabai's gesture-based Space switching and `SLSBridgedMoveWindowsToManagedSpaceOperation` (only 26.4 is verified);
  - Loop's report of new permission behaviour in the 27.3 beta.
- **Option-only hotkeys:** whether macOS 15.0's rule covered apps that are not sandboxed is unresolved; reports conflict. That 15.2 reversed it is confirmed.
- **Paraphrases.** A few quotes from the Hyprland Lua announcement, the KDE forum and LWN came through a page summarizer, so their wording is approximate.
- **Thin sentiment.** First-person likes were thin for macOS native tiling, Phoenix, GlazeWM and the GNOME extensions. None was found for Slate, which is archival.
- **Counts without details.** Some issues were checked only for their title and reaction count, so they support the counts, not the details.
