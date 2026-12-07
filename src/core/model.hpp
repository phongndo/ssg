#pragma once

// ssg's data model: the commands it accepts, the state it keeps, the events
// that change that state, and the effects it asks the platform to perform.
// Nothing here touches macOS, JSON or the clock; every event carries its time.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "core/keys.hpp"

namespace ssg {

inline constexpr std::string_view kVersion = "0.1.0";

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

  friend bool operator==(const Window&, const Window&) = default;
};

struct Screen {
  std::uint32_t id = 0;  // CGDirectDisplayID
  std::string name;
  Rect frame;    // the whole display
  Rect visible;  // without the menu bar and the Dock

  friend bool operator==(const Screen&, const Screen&) = default;
};

// At most this many windows are kept per app; more are ignored.
inline constexpr std::size_t kMaxWindowsPerApp = 256;

// ---------------------------------------------------------------------------
// Commands: one vocabulary for key bindings, Lua and IPC.

// Bring an app to the front: activate it if it runs, otherwise launch it.
struct Summon {
  std::string app;   // bundle id
  std::string path;  // optional: the bundle to launch
};
// Bring back the most recently active app other than the front one.
struct FocusPrevious {};
// Reply once an app is in front, or after a timeout. For scripts and bench.
struct WaitFront {
  std::string app;
  std::uint32_t timeout_ms = 2000;
};
struct Ping {};
struct QueryState {};
struct Reload {};
struct Doctor {};

using Command = std::variant<Summon, FocusPrevious, WaitFront, Ping, QueryState, Reload, Doctor>;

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

// ---------------------------------------------------------------------------
// State.

struct Capabilities {
  bool accessibility = false;   // AXIsProcessTrusted
  bool event_tap = false;       // the hotkey tap exists
  bool secure_input = false;    // macOS is hiding key presses from taps
  bool skylight_front = false;  // the private fallback for bringing apps forward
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
//   Launching  --deadline--> failed
// and any phase ends when the app becomes active.
struct PendingSummon {
  enum class Phase { Activating, Forcing, Launching };

  std::optional<ReplyTo> reply;
  AppRef app;
  Pid pid = 0;  // 0 until a launched app reports its pid
  Phase phase = Phase::Activating;
  std::uint64_t deadline = 0;
  Time started{};
};

// More wait.front requests than this at once are refused as busy.
inline constexpr std::size_t kMaxWaits = 1024;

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
  // Each app's focused window.
  std::map<Pid, WindowId> focused;
  std::vector<Screen> screens;  // the main display first
  std::vector<Binding> bindings;
  ConfigStatus config;
  Capabilities caps;
  // The latest summon wins, so at most one is in flight.
  std::optional<PendingSummon> summon;
  std::vector<PendingWait> waits;  // at most kMaxWaits
  std::vector<ReplyTo> reloads;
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
  std::string via;  // "activate", "skylight", "launch" or "none" when already in front
  double latency_ms = 0;
};
struct Fronted {
  std::string app;
  Pid pid = 0;
  double latency_ms = 0;
};
struct Reloaded {
  std::size_t bindings = 0;
};
struct Snapshot {
  State state;
};
struct DoctorReport {
  Capabilities caps;
  ConfigStatus config;
  std::vector<std::string> findings;  // empty when nothing needs attention
};

using Response = std::variant<Pong, Failure, Summoned, Fronted, Reloaded, Snapshot, DoctorReport>;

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
};
// One window moved, resized, was retitled, minimized or restored.
struct WindowUpdated {
  Window window;
  Time at{};
};
struct WindowFocused {
  Pid pid = 0;
  WindowId id = 0;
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

using Event = std::variant<Started, KeyDown, AppLaunched, AppTerminated, AppActivated, WindowsListed, WindowUpdated,
                           WindowFocused, ScreensChanged, LaunchFailed, RequestReceived, ScriptCommand, ConfigLoaded,
                           ConfigFailed, DeadlineFired, CapabilitiesChanged>;

// ---------------------------------------------------------------------------
// Effects: work the platform performs. Results come back as events.

// Ask an app to come forward with the public activation call.
struct Activate {
  Pid pid = 0;
};
// Bring an app forward through SkyLight, when public activation did not.
struct ForceFront {
  Pid pid = 0;
};
struct Launch {
  AppRef app;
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
// Call a Lua function bound to a key. Commands it issues come back as
// ScriptCommand events.
struct CallLua {
  LuaFunction function;
};
struct Reply {
  ReplyTo to;
  Response response;
};
struct Log {
  enum class Level { Info, Error };
  Level level = Level::Info;
  std::string message;
};

using Effect = std::variant<Activate, ForceFront, Launch, WatchWindows, UnwatchWindows, StartDeadline, LoadConfig,
                            CallLua, Reply, Log>;

}  // namespace ssg
