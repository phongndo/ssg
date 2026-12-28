#pragma once

// ssg's data model: the commands it accepts, the state it keeps, the events
// that change that state, and the effects it asks the platform to perform.
// Nothing here touches macOS, JSON or the clock; every event carries its time.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "core/flat_map.hpp"
#include "core/keys.hpp"

namespace ssg {

// From project() in CMakeLists.txt, the one place the version is written.
inline constexpr std::string_view kVersion = SSG_VERSION;

// Monotonic time since an arbitrary origin, supplied by the platform.
using Time = std::chrono::nanoseconds;
using Pid = std::int32_t;

struct AppRef {
  std::string bundle_id;
  // Where the app's bundle is, for launching that exact copy. May be empty.
  std::string path;

  friend bool operator==(const AppRef&, const AppRef&) = default;
};

struct RunningApp {
  Pid pid = 0;
  AppRef app;
  bool hidden = false;  // hidden with Cmd-H: its windows are out of sight
};

// A rectangle in points, in global coordinates with the origin at the top
// left of the main display and y growing down, as the Accessibility API uses.
struct Rect {
  double x = 0;
  double y = 0;
  double w = 0;
  double h = 0;

  friend bool operator==(const Rect&, const Rect&) = default;
};

// macOS's window number (CGWindowID): stable for the window's life.
using WindowId = std::uint32_t;

struct Window {
  WindowId id = 0;
  Pid pid = 0;
  std::string title;
  Rect frame;
  bool standard = true;  // an ordinary window, not a dialog, panel or sheet
  bool minimized = false;
  bool fullscreen = false;
  // The Desktop (Space) it is on: 0 if it is on none, on every one, or ssg
  // cannot tell (`ssg doctor` says whether it can).
  std::uint64_t space = 0;

  friend bool operator==(const Window&, const Window&) = default;
};

struct Screen {
  std::uint32_t id = 0;  // CGDirectDisplayID
  std::string name;
  Rect frame;               // the whole display
  Rect visible;             // without the menu bar and the Dock
  std::uint64_t space = 0;  // the Desktop it shows, 0 if unknown

  friend bool operator==(const Screen&, const Screen&) = default;
};

// At most this many windows are kept per app; more are ignored.
inline constexpr std::size_t kMaxWindowsPerApp = 256;

// ---------------------------------------------------------------------------
// Commands: one vocabulary for key bindings, Lua and IPC.

// Bring an app to the front with a window showing, as clicking it in the
// Dock does: activate it if it shows a window, reopen it if it runs without
// one (closed to the background, or all minimized), launch it if it does not
// run, unless `launch` is false.
struct Summon {
  std::string app;   // bundle id
  std::string path;  // optional: the bundle to launch
  bool launch = true;
};
// Bring back the most recently active app other than the front one.
struct FocusPrevious {};
// Focus a window: raise it and bring its app forward.
struct WindowFocus {
  WindowId id = 0;
};
// Move and resize a window. Values are rounded to whole points; the app may
// round further (Terminal snaps to its character grid), and its frame is the
// one ssg reports.
struct WindowFrame {
  WindowId id = 0;
  double x = 0;
  double y = 0;
  double w = 0;
  double h = 0;
};
// Reply once an app is in front, or after a timeout. For scripts and bench.
struct WaitFront {
  std::string app;
  std::uint32_t timeout_ms = 2000;
};
struct Ping {};
struct QueryState {};
struct Reload {};
struct Doctor {};
// Keep a string under a key until ssg stops, so Lua state such as a layout
// survives `ssg reload`. An empty value removes the key.
struct StoreSet {
  std::string key;
  std::string value;
};

using Command = std::variant<Summon, FocusPrevious, WindowFocus, WindowFrame, WaitFront, Ping, QueryState, Reload,
                             Doctor, StoreSet>;

// Each command's method name, in the variant's order.
inline constexpr std::array<std::string_view, std::variant_size_v<Command>> kMethodNames = {
    "summon", "focus.previous", "window.focus", "window.frame", "wait.front",
    "ping",   "state",          "reload",       "doctor",       "store.set"};

inline constexpr std::size_t kMaxStoreKeys = 64;
inline constexpr std::size_t kMaxStoreKey = 64;
inline constexpr std::size_t kMaxStoreValue = std::size_t{256} << 10;

// Whether a key or a Lua function may run a command: not those that only
// answer a client.
bool keyable(const Command& command);

// The method name a command has in IPC and Lua.
std::string_view method_name(const Command& command);

// A Lua function the config bound to a key. The config's Lua runs outside
// the core, so the core holds only this handle. `generation` names the config
// load the function belongs to; after a reload, older handles do nothing.
struct LuaFunction {
  std::uint64_t generation = 0;
  std::uint32_t index = 0;

  friend bool operator==(const LuaFunction&, const LuaFunction&) = default;
};

// What a key does: run a command, or call a Lua function.
using Action = std::variant<Command, LuaFunction>;

struct Binding {
  Chord chord;
  Action action;
  std::string source;  // "init.lua:12"
};

// A Lua function the config asked to run when something happens:
//   "window.created"  a window opened while ssg runs. Windows that were open
//                     when ssg started do not count, so a restart moves
//                     nothing.
//   "window.closed"   a window closed, or its app quit. The window is passed
//                     as it was last seen. A window on another Desktop has
//                     not closed.
//   "window.state"    a window was minimized or restored, entered or left
//                     full screen, moved to another Desktop, or its app was
//                     hidden or shown.
//   "window.changed"  you moved or resized a window with the mouse and let
//                     go. Changes ssg made, and changes an app or a keyboard
//                     shortcut made, do not count.
//   "screen.changed"  the display list, its geometry or its Desktops changed.
//                     No argument. Read the new list with ssg.screens().
struct Hook {
  std::string event;
  LuaFunction function;
  std::string source;
};
inline constexpr std::string_view kWindowCreated = "window.created";
inline constexpr std::string_view kWindowChanged = "window.changed";
inline constexpr std::string_view kWindowClosed = "window.closed";
inline constexpr std::string_view kWindowState = "window.state";
inline constexpr std::string_view kScreenChanged = "screen.changed";

// ---------------------------------------------------------------------------
// State.

struct Capabilities {
  bool accessibility = false;   // AXIsProcessTrusted
  bool event_tap = false;       // the hotkey tap exists
  bool secure_input = false;    // macOS is hiding key presses from taps
  bool skylight_front = false;  // the private fallback for bringing apps forward
  bool spaces = false;          // SkyLight says which Desktop each window is on
  bool under_launchd = false;   // permissions are ssg's own, not a terminal's
  // The app whose privacy grants ssg runs under: ssg itself under launchd,
  // otherwise the terminal that started it.
  std::string permission_owner;
};

struct ConfigStatus {
  std::string path;
  bool loaded = false;
  std::string error;
  std::size_t bindings = 0;
};

// Who to answer: an IPC client and the JSON-RPC id it used, kept as raw JSON.
struct ReplyTo {
  std::uint64_t client = 0;
  std::string id;

  friend bool operator==(const ReplyTo&, const ReplyTo&) = default;
};

// A summon in flight. Its phase is a small state machine:
//   Activating --deadline--> Forcing --deadline--> failed
//   Reopening  --deadline--> Forcing --deadline--> failed
//   Launching  --deadline--> failed
// and any phase ends when the app becomes active, or, for an app already in
// front, when a window of its shows.
struct PendingSummon {
  enum class Phase { Activating, Reopening, Forcing, Launching };

  std::optional<ReplyTo> reply;
  AppRef app;
  Pid pid = 0;  // 0 until a launched app reports its pid
  Phase phase = Phase::Activating;
  std::uint64_t deadline = 0;
  Time started{};
};

// More wait.front requests than this at once are refused as busy.
inline constexpr std::size_t kMaxWaits = 1024;
// Bound the queued loads and request IDs while a native Lua call is blocked.
inline constexpr std::size_t kMaxPendingReloads = 16;

// A window frame being set. The platform answers each MoveWindow with exactly
// one WindowFramed, so this always resolves: on that answer, at its deadline,
// or when the window goes away.
struct PendingFrame {
  Rect target;
  std::optional<ReplyTo> reply;
  std::uint64_t seq = 0;  // the MoveWindow it waits for; also its deadline
  Time started{};
};

// A window.focus in flight: the raise comes first, then its app is summoned.
struct PendingFocus {
  WindowId id = 0;
  std::optional<ReplyTo> reply;
  std::uint64_t seq = 0;  // the RaiseWindow it waits for; also its deadline
  Time started{};
};

struct PendingWait {
  ReplyTo reply;
  std::string app;
  std::uint64_t deadline = 0;
  Time started{};
};

struct State {
  // Regular (Dock) apps, most recently active first.
  std::vector<RunningApp> apps;
  std::optional<Pid> front;
  // Windows as the Accessibility API reports them (the Spaces on screen, as
  // far as tested), grouped by app. ssg keeps them current from
  // notifications and never asks macOS on demand.
  std::vector<Window> windows;
  // Windows on a Desktop that is not showing, as last seen: macOS does not
  // report them, but they have not closed. They come back without
  // window.created and keep their homes.
  FlatMap<WindowId, Window> elsewhere;
  // Each app's focused window.
  FlatMap<Pid, WindowId> focused;
  std::vector<Screen> screens;  // the main display first
  // Apps running when ssg started whose windows ssg has not listed yet: their
  // first listing is what was already open, not windows being created.
  FlatSet<Pid> unlisted;
  std::vector<Binding> bindings;
  std::vector<Hook> hooks;
  ConfigStatus config;
  Capabilities caps;
  // The latest summon wins, so at most one is in flight.
  std::optional<PendingSummon> summon;
  std::vector<PendingWait> waits;  // at most kMaxWaits
  FlatMap<WindowId, PendingFrame> framing;
  std::optional<PendingFocus> focusing;
  // Where each window belongs: the frame ssg last put it at, or where it was
  // when ssg first saw it. A window dragged away can be sent back here.
  FlatMap<WindowId, Rect> homes;
  // Whether the left mouse button is down, from the event tap.
  bool pointer_down = false;
  // Windows the mouse moved or resized away from home since the button last
  // went down. window.changed runs for each once.
  FlatSet<WindowId> dragged;
  // When the button last came up after the pointer travelled: an app can
  // report a move it made during the drag a little after the release.
  std::optional<Time> released;
  // Where the left button last came up, in global points.
  double pointer_x = 0;
  double pointer_y = 0;
  // Strings Lua keeps across reloads (store.set).
  std::map<std::string, std::string> store;
  // One entry per config load in flight, oldest first: who asked for it, if
  // anyone. Loads finish in order, so each result answers the front entry.
  std::deque<std::optional<ReplyTo>> reloads;
  std::uint64_t next_deadline = 1;
};

// ---------------------------------------------------------------------------
// Responses to commands.

struct Pong {
  std::string version;
};
struct Failure {
  std::string code;  // stable, for scripts: "timeout", "no_previous", ...
  std::string message;
};
struct Summoned {
  std::string app;
  Pid pid = 0;
  std::string via;  // "activate", "reopen", "skylight", "launch" or "none" when already in front
  double latency_ms = 0;
};
struct Fronted {
  std::string app;
  Pid pid = 0;
  double latency_ms = 0;
};
struct Framed {
  WindowId id = 0;
  Rect frame;       // where the window ended up
  std::string via;  // "set", or "none" when it was there already
  double latency_ms = 0;
};
struct Reloaded {
  std::size_t bindings = 0;
};
struct Stored {
  std::string key;
};
struct DoctorReport {
  Capabilities caps;
  ConfigStatus config;
  std::vector<std::string> findings;  // empty when nothing needs attention
};

using Response = std::variant<Pong, Failure, Summoned, Fronted, Framed, Reloaded, DoctorReport, Stored>;

// ---------------------------------------------------------------------------
// Events: facts the platform reports.

struct Started {
  std::vector<RunningApp> apps;  // most recently active first, as best known
  std::optional<Pid> front;
  Capabilities caps;
  std::string config_path;
  Time at{};
};
// A key press that matched a binding; the tap has already swallowed it.
struct KeyDown {
  Chord chord;
  bool repeat = false;
  Time at{};
};
struct AppLaunched {
  RunningApp app;
  Time at{};
};
struct AppTerminated {
  Pid pid = 0;
  Time at{};
};
struct AppActivated {
  Pid pid = 0;
  Time at{};
};
// The windows an app has on the Spaces on screen, front to back, and its
// focused window. Replaces what ssg knew of that app's windows.
struct WindowsListed {
  Pid pid = 0;
  std::vector<Window> windows;
  std::optional<WindowId> focused;
  Time at{};
  // Windows the app had that macOS no longer reports because they are on a
  // Desktop that is not showing. Any other window missing has closed.
  std::vector<WindowId> elsewhere = {};
};
// One window moved, resized, was retitled, minimized or restored.
struct WindowUpdated {
  Window window;
  Time at{};
};
struct WindowFocused {
  Pid pid = 0;
  WindowId id = 0;  // 0: the app confirmed it has no focused window
  Time at{};
};
// The answer to one RaiseWindow.
struct WindowRaised {
  WindowId id = 0;
  std::uint64_t seq = 0;
  std::string error;  // empty on success
  Time at{};
};
// The left mouse button went down or up.
struct PointerChanged {
  bool down = false;
  // On release: whether the pointer travelled while the button was down, so
  // a drag, not a click.
  bool travelled = false;
  Time at{};
  // Where the pointer was, in global points.
  double x = 0;
  double y = 0;
};
// The answer to one MoveWindow: the window as it ended up, or why not.
struct WindowFramed {
  WindowId id = 0;
  std::uint64_t seq = 0;
  std::optional<Window> window;
  std::string error;  // empty on success
  Time at{};
};
struct ScreensChanged {
  std::vector<Screen> screens;
  Time at{};
};
struct LaunchFailed {
  std::string bundle_id;
  std::string message;
  Time at{};
};
struct RequestReceived {
  ReplyTo from;
  Command command;
  Time at{};
};
// A command a Lua function issued. It runs like a key's command: no one
// waits for its reply.
struct ScriptCommand {
  Command command;
  Time at{};
};
struct ConfigLoaded {
  std::vector<Binding> bindings;
  std::vector<Hook> hooks;
  Time at{};
};
struct ConfigFailed {
  std::string error;
  Time at{};
};
struct DeadlineFired {
  std::uint64_t id = 0;
  Time at{};
};
struct CapabilitiesChanged {
  Capabilities caps;
  Time at{};
};
// An app was hidden (Cmd-H) or shown again.
struct AppHidden {
  Pid pid = 0;
  bool hidden = false;
  Time at{};
};

using Event = std::variant<Started, KeyDown, AppLaunched, AppTerminated, AppActivated, WindowsListed, WindowUpdated,
                           WindowFocused, WindowFramed, WindowRaised, PointerChanged, ScreensChanged, LaunchFailed,
                           RequestReceived, ScriptCommand, ConfigLoaded, ConfigFailed, DeadlineFired,
                           CapabilitiesChanged, AppHidden>;

// Each event type's name, in the variant's order: for logs and recordings.
inline constexpr std::array<std::string_view, std::variant_size_v<Event>> kEventNames = {
    "Started",        "KeyDown",        "AppLaunched",   "AppTerminated",       "AppActivated",
    "WindowsListed",  "WindowUpdated",  "WindowFocused", "WindowFramed",        "WindowRaised",
    "PointerChanged", "ScreensChanged", "LaunchFailed",  "RequestReceived",     "ScriptCommand",
    "ConfigLoaded",   "ConfigFailed",   "DeadlineFired", "CapabilitiesChanged", "AppHidden",
};

// An event's type name, such as "WindowsListed": for logs and recordings.
std::string_view event_name(const Event& event);
// The names of all event types, in the variant's order.
std::span<const std::string_view> event_names();

// ---------------------------------------------------------------------------
// Effects: work the platform performs. Results come back as events.

// Ask an app to come forward with the public activation call.
struct Activate {
  Pid pid = 0;
};
// Ask an app to show a window and come forward, as a click on its Dock icon
// does: for an app that runs with no window showing.
struct Reopen {
  Pid pid = 0;
};
// Bring an app forward through SkyLight, when public activation did not.
struct ForceFront {
  Pid pid = 0;
};
struct Launch {
  AppRef app;
};
// Set a window's frame. The platform skips the position or size call when it
// already matches, drops a set a later one for the same window replaced, and
// answers each with one WindowFramed.
struct MoveWindow {
  Pid pid = 0;
  WindowId id = 0;
  Rect target;
  std::uint64_t seq = 0;
};
// Raise a window within its app and make it the app's main window.
// Answered by exactly one WindowRaised, unless the app goes away first.
struct RaiseWindow {
  Pid pid = 0;
  WindowId id = 0;
  std::uint64_t seq = 0;
};
// Start or stop following an app's windows.
struct WatchWindows {
  Pid pid = 0;
};
struct UnwatchWindows {
  Pid pid = 0;
};
// Deliver DeadlineFired{id} at `at`.
struct StartDeadline {
  std::uint64_t id = 0;
  Time at{};
};
struct LoadConfig {
  std::string path;
};
// A window that has gone, as last seen: for window.closed, whose functions
// read the window as they would any other.
struct Gone {
  Window window;
  std::optional<Rect> home;
  std::optional<RunningApp> app;  // its app's bundle id and hidden state
};
// Call a Lua function bound to a key or a hook. Commands it issues come back
// as ScriptCommand events.
struct CallLua {
  LuaFunction function;
  // For a hook: the window it is about, passed to the function. The call is
  // skipped if the window has gone by the time it runs.
  std::optional<WindowId> window;
  // For window.closed: the window as it was last seen, passed instead.
  std::optional<Gone> gone = std::nullopt;
};
struct Reply {
  ReplyTo to;
  Response response;
};
// A state request's only effect. Serialize this step's state on the main
// thread before the next event. Only the resulting string leaves the thread.
struct ReplyState {
  ReplyTo to;
};
struct Log {
  enum class Level { Info, Error };
  Level level = Level::Info;
  std::string message;
};

using Effect = std::variant<Activate, Reopen, ForceFront, Launch, MoveWindow, RaiseWindow, WatchWindows, UnwatchWindows,
                            StartDeadline, LoadConfig, CallLua, Reply, Log, ReplyState>;

// Trace names in variant order. Both kinds of reply count as "Reply".
inline constexpr std::array<std::string_view, std::variant_size_v<Effect>> kEffectNames = {
    "Activate",       "Reopen",        "ForceFront", "Launch",  "MoveWindow", "RaiseWindow", "WatchWindows",
    "UnwatchWindows", "StartDeadline", "LoadConfig", "CallLua", "Reply",      "Log",         "Reply"};

}  // namespace ssg
