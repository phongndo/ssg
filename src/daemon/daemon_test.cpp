// Run the real macOS daemon, reducer and Lua queue against a small desktop.
// This executable provides the platform functions itself. It never links
// the native event tap, Accessibility observers or real window controls.
#include "daemon/daemon.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

#include "core/inventory.hpp"
#include "ipc/ipc.hpp"
#include "platform/mac.hpp"
#include "platform/status.hpp"

namespace ssg::platform {
using namespace std::chrono_literals;

namespace fixture {

std::multimap<Time, std::function<void()>> work;
std::mutex mutex;
std::condition_variable changed;
std::vector<Window> windows{{101, 42, "A", {40, 60, 600, 420}}, {102, 42, "B", {460, 80, 470, 600}}};
Screen screen{5, "Sample display", {0, 0, 1280, 900}, {0, 24, 1280, 876}, 3};
LayoutGate gate;
std::vector<Chord> chords;
std::optional<HotkeyTap::Drag> drag;
std::function<void()> lost, motion, request, transitioning;
std::function<void(ScreensChanged)> settled;
std::function<void(MenuAction)> choose;
Post events, input;
std::optional<MenuState> menu;
std::optional<Inspection> inspector;
std::optional<HighlightTarget> outline;
int writes = 0, attempt = 0;
bool paused = false;
bool trusted = true;
bool interrupt_next_write = false;
WindowId raised = 0;
std::string socket_path;

// Pump the main thread while Lua and IPC use their production queues.
void pump(Time deadline) {
  std::unique_lock lock(mutex);
  while (now() < deadline) {
    if (work.empty() || work.begin()->first > now()) {
      changed.wait_for(lock, (work.empty() ? deadline : std::min(deadline, work.begin()->first)) - now());
      continue;
    }
    auto next = std::move(work.begin()->second);
    work.erase(work.begin());
    lock.unlock();
    next();
    return;
  }
}
void wait_for(std::string_view label, auto test) {
  auto deadline = now() + 3s;
  while (!test() && now() < deadline) pump(deadline);
  REQUIRE_MESSAGE(test(), label);
}
// All previously posted window reports are processed before this marker.
void drain() {
  bool done = false;
  on_main([&] { done = true; });
  wait_for("main queue stalled", [&] { return done; });
}
// IPC dispatches back to the main thread. Pump it while the local client
// waits to avoid blocking the thread we are testing.
std::string receive(ipc::Client& client) {
  const auto deadline = now() + 3s;
  while (now() < deadline) {
    pump(now() + 5ms);
    auto result = client.receive(5ms);
    if (result) return *result;
    REQUIRE(result.error() == ipc::Client::kTimeout);
  }
  FAIL("missing IPC response");
  return {};
}
std::string rpc(std::string_view method, std::string_view params = "{}") {
  auto client = ipc::Client::connect(socket_path);
  REQUIRE(client);
  REQUIRE(client->send(proto::request_line(1, method, params)));
  return receive(*client);
}
void show() {
  menu.reset();
  request();
  wait_for("status menu", [] { return menu.has_value(); });
}
}  // namespace fixture
Time now() {
  return std::chrono::steady_clock::now().time_since_epoch();
}
void on_main_at(Time when, std::function<void()> f) {
  std::lock_guard lock(fixture::mutex);
  fixture::work.emplace(when, std::move(f));
  fixture::changed.notify_one();
}
void on_main(std::function<void()> f) {
  on_main_at(now(), std::move(f));
}
dispatch_queue_attr_t serial_queue() {
  return DISPATCH_QUEUE_SERIAL;
}
void log(Log::Level level, std::string_view message) {
  if (level == Log::Level::Error) MESSAGE(message);
}
Capabilities probe() {
  Capabilities c;
  c.accessibility = fixture::trusted;
  c.skylight_front = true;
  c.under_launchd = true;
  return c;
}
void stop_loop() {}

void show_setup(const std::function<void()>&) {
  FAIL("unexpected Accessibility setup");
}

struct Workspace::Impl {
  Post post;
};
Workspace::Workspace(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Workspace::~Workspace() = default;
std::unique_ptr<Workspace> Workspace::start(Post post) {
  return std::unique_ptr<Workspace>(new Workspace(std::make_unique<Impl>(std::move(post))));
}
std::vector<RunningApp> Workspace::running_apps() const {
  return {{42, {"com.example.Window", ""}}};
}
std::optional<Pid> Workspace::front() const {
  return 42;
}
void Workspace::activate(Pid pid) {
  impl_->post(AppActivated{pid, now()});
}
void Workspace::reopen(Pid) {}
void Workspace::launch(const AppRef&) {}
bool Workspace::force_front(Pid) {
  return false;
}

struct Windows::Impl {};
Windows::Windows(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Windows::~Windows() = default;
std::unique_ptr<Windows> Windows::start(Post post, std::function<void()> transitioning,
                                        std::function<void(ScreensChanged)> settled) {
  fixture::transitioning = std::move(transitioning);
  fixture::settled = std::move(settled);
  fixture::events = std::move(post);
  fixture::events(ScreensChanged{{fixture::screen}, now()});
  return std::unique_ptr<Windows>(new Windows(nullptr));
}
std::uint64_t Windows::layout_epoch() const {
  return fixture::gate.layout_epoch();
}
bool Windows::transitioning() const {
  return fixture::gate.transitioning();
}
void Windows::set_paused(bool value) {
  fixture::gate.set_paused(value);
}
void Windows::watch(Pid pid) {
  fixture::events(WindowsListed{pid, fixture::windows, 101, now()});
}
void Windows::unwatch(Pid) {}
void Windows::set_frame(Pid, WindowId id, Rect rectangle, std::uint64_t seq, std::uint64_t generation) {
  using namespace fixture;
  REQUIRE(gate.writable(gate.layout_epoch()));
  auto it = std::ranges::find(windows, id, &Window::id);
  REQUIRE(it != windows.end());
  it->frame = rectangle;
  ++writes;
  it->generation = generation;
  events(WindowFramed{id, seq, *it, "", now()});
  if (std::exchange(interrupt_next_write, false)) {
    gate.begin();
    transitioning();
  }
}
void Windows::raise(Pid, WindowId id, std::uint64_t seq, std::uint64_t) {
  fixture::raised = id;
  fixture::events(WindowRaised{id, seq, "", now()});
}
void Windows::cancel_raise() {}
void Windows::verify_focus(Pid pid, std::uint64_t seq) {
  const auto it = std::ranges::find(fixture::windows, fixture::raised, &Window::id);
  REQUIRE(it != fixture::windows.end());
  fixture::events(WindowFocused{pid, it->id, now(), seq, it->generation});
}

struct HotkeyTap::Impl {};
HotkeyTap::HotkeyTap(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HotkeyTap::~HotkeyTap() {
  fixture::chords.clear();
}
std::expected<std::unique_ptr<HotkeyTap>, std::string> HotkeyTap::start(bool, Post post, std::function<void()> lost,
                                                                        std::function<void()> motion) {
  fixture::lost = std::move(lost);
  fixture::motion = std::move(motion);
  fixture::input = std::move(post);
  ++fixture::attempt;
  return std::unique_ptr<HotkeyTap>(new HotkeyTap(nullptr));
}
bool HotkeyTap::live() const {
  return true;
}
void HotkeyTap::set_chords(std::vector<Chord> v) {
  fixture::chords = std::move(v);
}
std::optional<HotkeyTap::Drag> HotkeyTap::drag(bool) {
  return fixture::drag;
}
std::optional<Rect> drag_bounds(WindowId, Pid) {
  return {};
}
struct Highlight::Impl {};
Highlight::Highlight() = default;
Highlight::~Highlight() = default;
void Highlight::update(std::optional<HighlightTarget> t) {
  fixture::outline = t;
}

struct StatusMenu::Impl {};
StatusMenu::StatusMenu(std::function<void()> open, std::function<void(MenuAction)> choose) {
  fixture::request = std::move(open);
  fixture::choose = std::move(choose);
}
StatusMenu::~StatusMenu() = default;
void StatusMenu::set_paused(bool v) {
  fixture::paused = v;
}
void StatusMenu::show(const MenuState& v) {
  fixture::menu = v;
}
void StatusMenu::inspect(const Inspection& info) {
  fixture::inspector = info;
}
void StatusMenu::dismiss_inspection() {
  fixture::inspector.reset();
}
void StatusMenu::notice(const std::string& message) {
  FAIL(message);
}

// The scripted user interacts with the same callbacks as the status item,
// event tap and window observers. Only the operating system is simulated.
void run_loop(const std::function<void()>&, bool has_menu) {
  using namespace fixture;

  REQUIRE(has_menu);
  wait_for("config and bindings", [] { return chords.size() == 1; });
  REQUIRE(writes == 0);
  show();
  REQUIRE((menu->desktop == "Sample display  ·  Stack  ·  2 windows" && menu->inspect && !menu->paused));
  choose(MenuAction::Inspect);
  wait_for("inspect focus and match first rule", [] {
    return inspector && inspector->window.id == 101 && inspector->decision == "Tiled" &&
           inspector->reason == "Rule 1 was the first match.";
  });
  choose(MenuAction::Split);
  wait_for("switch layout", [] { return writes >= 2; });
  drain();
  show();
  REQUIRE((menu->layout == "bsp" && menu->undo));
  auto a = windows[0].frame, b = windows[1].frame;
  REQUIRE(a.x != b.x);

  // Drag across an equal-sized split. The preview must not move a window.
  {
    const auto initial = writes;
    Time pressed = now();
    input(PointerChanged{true, false, pressed, a.x + 60, a.y + 12});
    drag = HotkeyTap::Drag{101, pressed, b.x + 60, b.y + 12};
    auto moved = windows[0];
    moved.frame.x = b.x;
    windows[0] = moved;
    events(WindowUpdated{moved, now()});
    motion();
    wait_for("see white swap outline before release",
             [] { return outline && outline->id == 102 && outline->style.color == 0xffffff; });
    REQUIRE(writes == initial);
    REQUIRE((outline->frame.x == b.x && outline->frame.w == b.w));
    drag.reset();
    input(PointerChanged{false, true, now(), b.x + 60, b.y + 12});
  }
  wait_for("swap lands on predicted tile",
           [&] { return windows[1].frame.x == a.x && windows[0].frame.x == b.x && !outline; });
  drain();
  show();
  REQUIRE(menu->undo);
  choose(MenuAction::Undo);
  wait_for("undo swap", [&] { return windows[0].frame == a && windows[1].frame == b; });
  drain();
  show();
  REQUIRE(menu->redo);
  choose(MenuAction::Redo);
  wait_for("redo swap", [&] { return windows[0].frame.x == b.x && windows[1].frame.x == a.x; });

  drain();
  show();
  choose(MenuAction::Outline);
  REQUIRE(outline);
  choose(MenuAction::Pause);
  REQUIRE((chords.empty() && paused && !outline));
  auto before = writes;
  windows.push_back({103, 42, "C", {120, 200, 240, 300}});
  events(WindowsListed{42, windows, 101, now()});
  drain();
  show();
  REQUIRE((menu->paused && !menu->editable && !menu->undo && writes == before));

  choose(MenuAction::Resume);
  wait_for("resume reconciles windows created while paused",
           [&] { return writes > before && !chords.empty() && !paused; });
  drain();
  show();
  REQUIRE(menu->desktop == "Sample display  ·  Split  ·  3 windows");

  auto original = chords;
  auto previous_lost = lost;
  lost();
  wait_for("replacement listener receives current chords", [&] { return attempt == 2 && original == chords; });
  previous_lost();
  drain();
  show();
  REQUIRE(menu->notice.empty());

  REQUIRE(outline);
  gate.begin();
  transitioning();
  REQUIRE_FALSE(outline);
  before = writes;
  windows.push_back({104, 42, "D", {100, 100, 400, 300}});
  events(WindowsListed{42, windows, 101, now()});
  drain();
  // The new inventory and old geometry must never reach a Lua hook
  // together, nor should an external plan be admitted against them.
  REQUIRE(rpc("window.frame", R"({"id":101,"x":0,"y":0,"w":500,"h":460})").contains("busy"));
  REQUIRE(rpc("explain", R"({"focused":true})").contains("busy"));
  REQUIRE(raised == 0);
  show();
  REQUIRE_FALSE(menu->editable);
  REQUIRE(writes == before);
  auto epoch = gate.refresh();
  REQUIRE(gate.settle(epoch));
  screen.name = "Updated display";
  settled(ScreensChanged{{screen}, now(), true});
  wait_for("the creation hook sees the settled screen",
           [&] { return raised == 104 && outline && outline->id == 104 && writes > before; });
  drain();
  show();
  REQUIRE(menu->desktop == "Updated display  ·  Split  ·  4 windows");
  REQUIRE(rpc("explain", R"({"focused":true})").contains(R"("id":104)"));

  // Doctor can observe a changed grant before the system notification.
  // No native Accessibility grant is read or changed by the fixture.
  REQUIRE(inspector);
  auto listener = ipc::Client::connect(socket_path);
  REQUIRE(listener);
  REQUIRE(listener->send(proto::request_line(1, "subscribe", R"({"channel":"all"})")));
  REQUIRE(receive(*listener).contains(R"("id":104)"));
  trusted = false;
  REQUIRE(rpc("doctor").contains(R"("accessibility":false)"));
  REQUIRE((!inspector && !outline && chords.empty()));
  auto revoked = receive(*listener);
  REQUIRE(revoked.contains(R"("order":[])"));
  REQUIRE(revoked.contains(R"("removed":[)"));
  REQUIRE(revoked.contains(R"("focus":)"));
  REQUIRE(revoked.contains(R"("id":0)"));
  REQUIRE(rpc("state").contains(R"("windows":[])"));
  REQUIRE(rpc("explain", R"({"id":101})").contains("no_window"));
  show();
  REQUIRE_FALSE(menu->access);
  before = writes;
  for (auto& window : windows) window.generation += 4000;
  trusted = true;
  REQUIRE(rpc("doctor").contains(R"("accessibility":true)"));
  drain();
  show();
  REQUIRE((menu->inspect && menu->access && chords == original));
  REQUIRE(writes == before);
  REQUIRE(rpc("explain", R"({"focused":true})").contains(R"("id":101)"));

  // Interrupt a resume between commands. Ordinary Stack reflows leave
  // existing windows alone, so the second entrant needs the same baseline.
  choose(MenuAction::Stack);
  show();
  drain();
  REQUIRE(menu->layout == "stack");
  choose(MenuAction::Pause);
  before = writes;
  windows.push_back({105, 42, "E", {70, 80, 350, 300}});
  windows.push_back({106, 42, "F", {120, 220, 450, 400}});
  events(WindowsListed{42, windows, 101, now()});
  drain();
  interrupt_next_write = true;
  choose(MenuAction::Resume);
  wait_for("an AX worker detected motion in the middle of resume", [] { return gate.moving(); });
  drain();
  REQUIRE(writes == before + 1);
  REQUIRE(windows[4].frame != windows[5].frame);
  REQUIRE(gate.settle(gate.refresh()));
  settled(ScreensChanged{{screen}, now(), true});
  wait_for("both new Stack windows were tiled", [] { return windows[4].frame == windows[5].frame; });
  drain();
  REQUIRE(writes == before + 2);
  REQUIRE(windows[4].frame.w > 1200);

  // Pause after the refreshed inventory but before its geometry settles.
  // The pending creation belongs to neither a key nor a new pause entrant.
  for (bool resume_first : {false, true}) {
    gate.begin();
    transitioning();
    auto next = gate.refresh();
    windows.push_back({resume_first ? 108u : 107u, 42, "Pending", {50, 80, 380, 400}});
    events(WindowsListed{42, windows, 101, now()});
    drain();
    before = writes;
    choose(MenuAction::Pause);
    show();
    REQUIRE((menu->paused && !menu->inspect));
    REQUIRE(rpc("explain", R"({"focused":true})").contains("busy"));
    if (resume_first) choose(MenuAction::Resume);
    REQUIRE(gate.settle(next));
    settled(ScreensChanged{{screen}, now(), true});
    if (!resume_first) {
      REQUIRE(writes == before);
      choose(MenuAction::Resume);
    }
    wait_for("the delayed creation was delivered after both gates opened",
             [&] { return windows.back().frame.w > 1200 && writes > before; });
    drain();
    show();
    REQUIRE((menu->inspect && !menu->paused));
  }
}
}  // namespace ssg::platform

TEST_CASE("daemon menu actions, drag prediction, pause, listener recovery and Space settlement") {
  namespace fs = std::filesystem;
  char directory[] = "/tmp/ssg-desktop.XXXXXX";
  REQUIRE(::mkdtemp(directory));
  struct Cleanup {
    fs::path folder;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(folder, ec);
    }
  } temp{directory};
  ssg::DaemonOptions options;
  options.socket_path = (temp.folder / "test.sock").string();
  options.config_path = (temp.folder / "init.lua").string();
  ssg::platform::fixture::socket_path = options.socket_path;
  std::ofstream(options.config_path) << R"(
    local tile = require("ssg.tile")
    tile.setup { layout = "stack", gap = 12, rules = {{ app = "com.example.Window", mode = "tile" }} }
    ssg.bind("alt-a", function() tile.layout("bsp") end)
    ssg.on("window.created", function(w)
      if w.id == 104 then
        ssg.run("window.focus", { id = ssg.screens()[1].name == "Updated display" and 104 or 102 })
      end
    end)
  )";
  REQUIRE(ssg::run_daemon(options) == 0);
  CHECK_FALSE(fs::exists(options.socket_path));
  const auto& gate = ssg::platform::fixture::gate;
  CHECK_FALSE(gate.writable(gate.layout_epoch()));
}
