// Tests for lua/ssg/tile.lua, the layouts that ship inside ssg: the module runs
// in the real Lua runtime against a simulated Mac whose windows go where the
// module's window.frame commands put them.

#include <doctest/doctest.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>

#include "config/config.hpp"
#include "core/keys.hpp"

using namespace ssg;

namespace {

constexpr Pid kApp = 1;
constexpr std::uint64_t kDesktop = 5;
const Rect kVisible{0, 30, 1000, 770};  // below the menu bar
// The area tiles fill: the visible area less the 10-point gap.
const Rect kArea{10, 40, 980, 750};

// A Mac with one display showing Desktop 5, and a config using ssg.tile.
struct Sim {
  std::filesystem::path path;
  config::Runtime lua;
  config::Config cfg;
  config::World world;
  int commands = 0;
  std::map<WindowId, double> min_width;  // apps that will not go narrower

  explicit Sim(std::string_view layout, std::string_view extra = "", std::string_view options = "") {
    static int n = 0;
    path = std::filesystem::temp_directory_path() / std::format("ssg-tile-test-{}-{}.lua", getpid(), ++n);
    std::ofstream(path) << std::format(R"(
local tile = require("ssg.tile")
tile.setup {{ layout = "{}", gap = 10, float = {{ "float.app" }}, {} }}
ssg.bind("alt-1", function() tile.layout("bsp") end)
ssg.bind("alt-3", function() tile.layout("stack") end)
ssg.bind("alt-h", function() tile.move("left") end)
ssg.bind("alt-l", function() tile.move("right") end)
ssg.bind("alt-f", function() tile.zoom() end)
ssg.bind("alt-space", function() tile.float() end)
ssg.bind("alt-g", function() tile.grow(0.1) end)
ssg.bind("alt-b", function() tile.balance() end)
ssg.bind("alt-tab", function() tile.cycle(1) end)
ssg.bind("alt-j", function() tile.focus("down") end)
ssg.bind("alt-shift-l", function() tile.focus("right") end)
ssg.bind("alt-c", function() tile.group("left") end)
ssg.bind("alt-v", tile.ungroup)
ssg.bind("alt-n", tile.next_in_group)
ssg.bind("alt-p", tile.previous_in_group)
ssg.bind("alt-u", tile.undo)
ssg.bind("alt-r", tile.redo)
ssg.bind("alt-s", function() tile.scroll(-1) end)
{}
)",
                                       layout, options, extra);
    Screen screen;
    screen.id = 1;
    screen.frame = {0, 0, 1000, 800};
    screen.visible = kVisible;
    screen.space = kDesktop;
    world.screens = {screen};
    world.apps = {{kApp, {"a.b", ""}}, {2, {"float.app", ""}}};
    world.front = kApp;
    load();
  }
  ~Sim() { std::filesystem::remove(path); }

  void load() {
    auto loaded = lua.load(path.string(), world, std::chrono::milliseconds(500));
    REQUIRE_MESSAGE(loaded, loaded.error());
    cfg = std::move(*loaded);
  }

  LuaFunction hook(std::string_view event) const {
    for (const auto& h : cfg.hooks) {
      if (h.event == event) return h.function;
    }
    FAIL("no hook for ", event);
    return {};
  }

  // Runs a Lua function and carries out its commands as macOS and ssg would.
  void run(LuaFunction fn, std::optional<WindowId> id = std::nullopt, const std::optional<Gone>& gone = std::nullopt,
           config::Batch batch = {}) {
    apply(lua.call(fn, world, std::chrono::milliseconds(500), id, gone, batch));
  }

  void apply(const std::expected<std::vector<Command>, std::string>& out) {
    REQUIRE_MESSAGE(out, out.error());
    for (const auto& c : *out) {
      ++commands;
      if (auto* f = std::get_if<WindowFrame>(&c)) {
        auto w = std::ranges::find(world.windows, f->id, &Window::id);
        REQUIRE_MESSAGE(w != world.windows.end(), "a frame for a window that is not there: ", f->id);
        w->frame = {f->x, f->y, f->w, f->h};
        if (auto m = min_width.find(f->id); m != min_width.end()) w->frame.w = std::max(w->frame.w, m->second);
        world.homes[f->id] = w->frame;
      } else if (auto* s = std::get_if<StoreSet>(&c)) {
        world.store.set(s->key, s->value);
      } else if (auto* focus = std::get_if<WindowFocus>(&c)) {
        auto w = std::ranges::find(world.windows, focus->id, &Window::id);
        REQUIRE(w != world.windows.end());
        world.focused[w->pid] = w->id;
        world.front = w->pid;
      }
    }
  }

  config::TileStatus status() {
    auto result = lua.tile_status(world);
    REQUIRE_MESSAGE(result, result.error());
    REQUIRE(result->has_value());
    return **result;
  }

  void key(std::string_view chord) {
    for (const auto& b : cfg.bindings) {
      if (b.chord == *parse_chord(chord)) return run(std::get<LuaFunction>(b.action));
    }
    FAIL("no binding for ", chord);
  }

  Window* find(WindowId id) {
    auto w = std::ranges::find(world.windows, id, &Window::id);
    return w == world.windows.end() ? nullptr : &*w;
  }

  // A window that was open before ssg started: no hook runs.
  void existing(WindowId id) {
    Window w;
    w.id = id;
    w.pid = kApp;
    w.frame = {200, 200, 300, 300};
    w.space = kDesktop;
    world.windows.push_back(w);
    world.homes[id] = w.frame;
  }

  // A window opens, focused, somewhere off its tile.
  void open(WindowId id, Pid pid = kApp, Rect at = {200, 200, 300, 300}) {
    Window w;
    w.id = id;
    w.pid = pid;
    w.frame = at;
    w.space = kDesktop;
    world.windows.push_back(w);
    world.homes[id] = w.frame;
    world.focused[pid] = id;
    world.front = pid;
    run(hook(kWindowCreated), id);
  }

  void close(WindowId id) {
    Window w = *find(id);
    Gone gone{w, world.homes[id], std::nullopt};
    for (const auto& app : world.apps) {
      if (app.pid == w.pid) gone.app = app;
    }
    std::erase_if(world.windows, [&](const Window& x) { return x.id == id; });
    world.homes.erase(id);
    if (world.focused[w.pid] == id) world.focused.erase(w.pid);
    run(hook(kWindowClosed), std::nullopt, gone);
  }

  void minimize(WindowId id, bool minimized) {
    find(id)->minimized = minimized;
    run(hook(kWindowState), id);
  }

  void dock_height(double height) {
    world.screens.front().visible.h = kVisible.h - height;
    run(hook(kScreenChanged));
  }

  void focus(WindowId id) {
    world.focused[find(id)->pid] = id;
    world.front = find(id)->pid;
  }

  // You drag a window to `frame` and let go with the pointer at (px, py).
  void drag(WindowId id, Rect frame, double px, double py) {
    find(id)->frame = frame;
    world.pointer_x = px;
    world.pointer_y = py;
    run(hook(kWindowChanged), id);
  }

  Rect frame(WindowId id) { return find(id)->frame; }
};

bool overlap(const Rect& a, const Rect& b) {
  return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

bool inside(const Rect& r, const Rect& area) {
  return r.x >= area.x - 0.5 && r.y >= area.y - 0.5 && r.x + r.w <= area.x + area.w + 0.5 &&
         r.y + r.h <= area.y + area.h + 0.5;
}

// The tiled windows on screen tile the area: inside it, no overlaps, and
// their areas (with the gaps) add up to it.
void check_tiled(Sim& sim) {
  std::vector<Rect> tiles;
  for (const auto& w : sim.world.windows) {
    if (!w.minimized && w.pid == kApp) tiles.push_back(w.frame);
  }
  double covered = 0;
  for (std::size_t i = 0; i < tiles.size(); ++i) {
    CHECK_MESSAGE(inside(tiles[i], kArea), tiles[i].x, " ", tiles[i].y, " ", tiles[i].w, " ", tiles[i].h);
    for (std::size_t j = i + 1; j < tiles.size(); ++j) CHECK_FALSE(overlap(tiles[i], tiles[j]));
    covered += (tiles[i].w + 10) * (tiles[i].h + 10);
  }
  if (!tiles.empty()) CHECK(covered == doctest::Approx((kArea.w + 10) * (kArea.h + 10)).epsilon(0.01));
}

}  // namespace

TEST_CASE("ssg.tile: loading moves nothing") {
  Sim sim("bsp");
  CHECK(sim.commands == 0);
}

TEST_CASE("ssg.tile: bsp splits the largest tile for each new window, and closing gives the space back") {
  Sim sim("bsp");
  sim.open(1);
  CHECK(sim.frame(1) == Rect{10, 40, 980, 750});
  sim.open(2);
  CHECK(sim.frame(1) == Rect{10, 40, 485, 750});  // side by side
  CHECK(sim.frame(2) == Rect{505, 40, 485, 750});
  sim.open(3);  // opened while 3 was focused: splits the largest, then by its long side
  check_tiled(sim);
  sim.open(4);
  sim.open(5);
  check_tiled(sim);
  sim.close(3);
  check_tiled(sim);
  sim.close(1);
  sim.close(2);
  sim.close(4);
  CHECK(sim.frame(5) == kArea);
}

TEST_CASE("ssg.tile: a minimized window gives its tile back and gets it again") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  Rect two = sim.frame(2);
  sim.minimize(2, true);
  CHECK(sim.frame(1) == kArea);
  sim.minimize(2, false);
  CHECK(sim.frame(2) == two);
  check_tiled(sim);
}

TEST_CASE("ssg.tile: stack fills new windows, leaves the others, and sends a dragged one home") {
  Sim sim("stack");
  sim.open(1);
  CHECK(sim.frame(1) == kArea);
  sim.key("alt-h");  // snap left: its new home
  Rect left = sim.frame(1);
  CHECK(left.w == doctest::Approx(485));
  sim.open(2);
  CHECK(sim.frame(2) == kArea);
  CHECK(sim.frame(1) == left);  // untouched
  sim.drag(1, {300, 300, 485, 750}, 400, 310);
  CHECK(sim.frame(1) == left);
}

TEST_CASE("ssg.tile: the hidden Dock releases a clamped stack and a snapped half") {
  Sim sim("stack");
  sim.open(1);
  sim.key("alt-h");
  Rect left = sim.frame(1);
  sim.open(2);
  sim.open(3);
  int before = sim.commands;
  sim.dock_height(88);
  CHECK(sim.commands == before);
  // AppKit moves some windows to the menu bar. Others stay at the
  // requested origin and ssg reads the shortened height back as their home.
  sim.find(1)->frame = {left.x, 30, left.w, 682};
  sim.find(2)->frame = sim.world.homes[2] = {10, 40, 980, 682};
  sim.open(4);  // opened while the Dock still held space
  CHECK(sim.frame(4).h == 662);
  sim.open(5);
  sim.key("alt-l");  // snapped while the display was short
  before = sim.commands;
  sim.dock_height(0);
  CHECK(sim.commands == before + 4);
  CHECK(sim.frame(1) == left);
  CHECK(sim.frame(2) == kArea);
  CHECK(sim.frame(3) == kArea);
  CHECK(sim.frame(4) == kArea);
  CHECK(sim.frame(5) == Rect{505, 40, 485, 750});
}

TEST_CASE("ssg.tile: Dock recovery skips floating, minimized, custom and other displays' windows") {
  Sim sim("stack");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  sim.open(1);
  sim.key("alt-space");
  sim.open(2);
  sim.minimize(2, true);
  sim.existing(3);
  sim.open(4, 2);
  sim.existing(5);
  sim.dock_height(88);
  for (WindowId id : {1, 2, 4}) sim.find(id)->frame = {10, 30, 980, 682};
  sim.find(3)->frame = sim.world.homes[3] = {10, 30, 640, 682};  // custom width
  sim.find(5)->frame = sim.world.homes[5] = {1010, 30, 980, 682};
  int before = sim.commands;
  sim.dock_height(0);
  CHECK(sim.commands == before);
}

TEST_CASE("ssg.tile: only the display and Desktop that lost the space recover it") {
  Sim sim("stack");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 682}, kDesktop});
  sim.existing(1);
  sim.existing(2);
  sim.find(1)->frame = sim.world.homes[1] = {10, 30, 980, 682};
  sim.find(2)->frame = sim.world.homes[2] = {1010, 30, 980, 682};
  sim.dock_height(88);
  sim.world.screens[0].space = ++sim.find(1)->space;
  for (auto& screen : sim.world.screens) screen.visible.h = kVisible.h;
  std::ranges::reverse(sim.world.screens);
  sim.run(sim.hook(kScreenChanged));
  CHECK(sim.commands == 1);
  CHECK(sim.frame(1) == Rect{10, 30, 980, 682});
  CHECK(sim.frame(2) == Rect{1010, 40, 980, 750});
}

TEST_CASE("ssg.tile: screen changes do not retain transient Desktop and display IDs") {
  Sim sim("stack", R"(
ssg.bind("alt-m", function()
  collectgarbage("collect")
  collectgarbage("collect")
  ssg.run("store.set", { key = "heap", value = tostring(collectgarbage("count")) })
end)
)");
  auto cycle = [&](int count) {
    auto& screen = sim.world.screens.front();
    for (int i = 0; i < count; ++i) {
      ++screen.id;
      ++screen.space;
      sim.dock_height(88);
      sim.dock_height(0);
    }
    sim.key("alt-m");
    return std::stod(sim.world.store.at("heap"));
  };
  const double warm = cycle(20);
  // Allow 64 KiB for Lua's internal tables after collection.
  CHECK(cycle(2000) < warm + 64);
}

TEST_CASE("ssg.tile: Dock recovery keeps the bsp split ratios") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  Rect left = sim.frame(1), right = sim.frame(2);
  sim.dock_height(88);
  sim.find(1)->frame.h = 682;
  sim.dock_height(0);
  CHECK(sim.frame(1) == left);
  CHECK(sim.frame(2) == right);
}

TEST_CASE("ssg.tile: in bsp, dropping a window on another swaps them; dragging an edge resizes the split") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  Rect one = sim.frame(1), two = sim.frame(2);
  // Window 1 dragged by its title bar and dropped over window 2's tile.
  sim.drag(1, {600, 60, one.w, one.h}, 700, 70);
  CHECK(sim.frame(1) == two);
  CHECK(sim.frame(2) == one);
  // Window 2, now on the left, dragged wider by its right edge.
  Rect left = sim.frame(2);
  sim.drag(2, {left.x, left.y, 690, left.h}, 700, 400);
  CHECK(sim.frame(2).w == doctest::Approx(690).epsilon(0.02));
  check_tiled(sim);
  // Any other drag goes back to the tile.
  Rect now = sim.frame(2);
  sim.drag(2, {now.x + 40, now.y + 40, now.w, now.h}, 100, 100);
  CHECK(sim.frame(2) == now);
}

TEST_CASE("ssg.tile: floating windows and apps stay out of the layout") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.focus(2);
  sim.key("alt-space");  // float window 2
  CHECK(sim.frame(1) == kArea);
  sim.drag(2, {50, 50, 300, 300}, 60, 60);
  CHECK(sim.frame(2) == Rect{50, 50, 300, 300});  // stays where you put it
  sim.key("alt-space");                           // back into the layout
  check_tiled(sim);
  sim.key("alt-u");
  CHECK(sim.frame(2) == Rect{50, 50, 300, 300});  // undo restores its floating position
  sim.key("alt-r");
  check_tiled(sim);
  sim.open(9, 2);  // an app on the float list
  CHECK(sim.frame(9) == Rect{200, 200, 300, 300});
}

TEST_CASE("ssg.tile: alt-tab cycles windows that were open before ssg started") {
  Sim sim("stack");
  sim.existing(1);
  sim.existing(2);
  sim.focus(1);
  sim.key("alt-tab");
  CHECK(sim.world.focused[kApp] == 2);
  sim.key("alt-tab");
  CHECK(sim.world.focused[kApp] == 1);
}

TEST_CASE("ssg.tile: focus moves to the window beside, or cycles in stack") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);  // right of 1
  sim.focus(1);
  sim.key("alt-shift-l");
  CHECK(sim.world.focused[kApp] == 2);
  sim.key("alt-shift-l");  // nothing further right
  CHECK(sim.world.focused[kApp] == 2);
  sim.key("alt-3");  // stack: both fill the screen
  sim.key("alt-j");
  CHECK(sim.world.focused[kApp] == 1);
}

TEST_CASE("ssg.tile: minimizing one of many windows lays out the rest in one call") {
  Sim sim("bsp");
  for (WindowId id = 1; id <= 40; ++id) sim.open(id);
  check_tiled(sim);
  sim.minimize(7, true);  // fails the test if the call issues too many commands
  check_tiled(sim);
  int before = sim.commands;
  sim.run(sim.hook(kWindowState), WindowId{3});  // nothing changed: only the save
  CHECK(sim.commands - before == 1);
}

TEST_CASE("ssg.tile: a reducer batch reflows each BSP Desktop once and saves only after its last hook") {
  Sim sim("bsp");
  constexpr WindowId count = 16;
  for (WindowId id = 1; id <= count; ++id) sim.existing(id);
  sim.focus(count);
  // Every callback sees one immutable World, even when earlier callbacks
  // already issued frame requests. This exposes redundant layout passes.
  auto check = [&](std::string_view hook, WindowId n, std::uint64_t batch, WindowId frames) {
    std::size_t total = 0;
    for (WindowId id = 1; id <= n; ++id) {
      auto out = sim.lua.call(sim.hook(hook), sim.world, std::chrono::milliseconds(500), id, std::nullopt,
                              config::Batch{batch, id, n});
      REQUIRE_MESSAGE(out, out.error());
      for (auto& cmd : *out) {
        if (std::holds_alternative<WindowFrame>(cmd)) {
          ++total;
        } else {
          REQUIRE(std::holds_alternative<StoreSet>(cmd));
          CHECK(id == n);
          sim.world.store.set("ssg.tile", std::get<StoreSet>(cmd).value);
        }
      }
      if (id == n) {
        REQUIRE_FALSE(out->empty());
        CHECK(std::holds_alternative<StoreSet>(out->back()));
      }
    }
    CHECK(total == frames);
  };
  check(kWindowCreated, count, 17, count);
  sim.load();
  for (WindowId id = 1; id <= count / 2; ++id) sim.find(id)->minimized = true;
  check(kWindowState, count / 2, 18, count / 2);
  sim.load();
  sim.key("alt-b");
  check_tiled(sim);
}

TEST_CASE("ssg.tile: arranging a full app listing still leaves space to save the layout") {
  Sim sim("bsp");
  for (WindowId id = 1; id <= kMaxWindowsPerApp; ++id) sim.existing(id);
  sim.focus(1);
  sim.key("alt-1");
  CHECK(sim.commands == kMaxWindowsPerApp + 1);
}

TEST_CASE("ssg.tile: batching leaves custom layout callbacks and saves in order") {
  Sim sim("bsp", R"(
local arrange = tile.layouts.bsp.arrange
tile.layouts.bsp.arrange = function(ws, ids, area)
  ws.calls = (ws.calls or 0) + 1
  return arrange(ws, ids, area)
end
)");
  sim.existing(1);
  sim.existing(2);
  for (WindowId id = 1; id <= 2; ++id) {
    auto out = sim.lua.call(sim.hook(kWindowCreated), sim.world, std::chrono::milliseconds(500), id, std::nullopt,
                            config::Batch{21, id, 2});
    REQUIRE_MESSAGE(out, out.error());
    REQUIRE_FALSE(out->empty());
    REQUIRE(std::holds_alternative<StoreSet>(out->back()));
    CHECK(std::get<StoreSet>(out->back()).value.find(std::format("[\"calls\"]={}", id)) != std::string::npos);
  }
}

TEST_CASE("ssg.tile: a window its app keeps wider than its tile still swaps when dropped") {
  Sim sim("bsp");
  sim.min_width[1] = 600;  // wider than its 485-point tile
  sim.open(1);
  sim.open(2);
  Rect one = sim.frame(1);
  CHECK(one.w == 600);
  // Dragged by its title bar onto window 2's tile, its size unchanged.
  sim.drag(1, {one.x + 300, one.y + 20, one.w, one.h}, 800, 300);
  CHECK(sim.frame(2).x == 10);  // window 2 took the left tile
  CHECK(sim.frame(1).x == 505);
}

TEST_CASE("ssg.tile: two displays showing one Desktop each lay out their own windows") {
  Sim sim("bsp");
  Screen second;
  second.id = 2;
  second.frame = {1000, 0, 1000, 800};
  second.visible = {1000, 30, 1000, 770};
  second.space = kDesktop;  // "Displays have separate Spaces" off: the same Desktop
  sim.world.screens.push_back(second);
  sim.open(1);
  sim.open(2, kApp, {1200, 200, 300, 300});
  CHECK(sim.frame(1) == kArea);
  CHECK(sim.frame(2) == Rect{1010, 40, 980, 750});
  sim.open(3, kApp, {1300, 300, 300, 300});
  CHECK(sim.frame(1) == kArea);  // the first display is untouched
  CHECK(sim.frame(3).x >= 1010);
}

TEST_CASE("ssg.tile: a window discovered on a second display leaves its old layout") {
  Sim sim("stack");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  constexpr WindowId id = 74235;
  sim.open(id);
  sim.key("alt-1");  // the old display also holds the window in its BSP tree
  sim.find(id)->frame.x += 1000;
  sim.key("alt-tab");  // discovers the window on the second display
  auto& saved = sim.world.store.at("ssg.tile");
  REQUIRE(saved.find("74235") != std::string::npos);
  CHECK(saved.find("74235") == saved.rfind("74235"));  // just the new display's stack order
  sim.load();
  sim.close(id);
  CHECK(sim.world.store.at("ssg.tile").find("74235") == std::string::npos);
}

TEST_CASE("ssg.tile: closing a window also cleans up duplicate memberships saved by older configs") {
  Sim sim("stack");
  sim.existing(74235);
  sim.world.store.set("ssg.tile", R"({spaces={["d5:1"]={layout="bsp",order={74235},tree={id=74235}},
                                             ["d5:2"]={layout="stack",order={74235},zoomed=74235}}})");
  sim.load();
  sim.close(74235);
  CHECK(sim.world.store.at("ssg.tile").find("74235") == std::string::npos);
}

TEST_CASE("ssg.tile: growing beside a minimized window grows the split on screen") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.open(3);
  // The window 3 split from shares its column; minimize it.
  WindowId sibling = sim.frame(1).x == sim.frame(3).x ? 1 : 2;
  sim.minimize(sibling, true);
  Rect before = sim.frame(3);
  sim.focus(3);
  sim.key("alt-g");
  CHECK(sim.frame(3).w != before.w);
  check_tiled(sim);
}

TEST_CASE("ssg.tile: zoom fills the screen and gives the tile back") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  Rect two = sim.frame(2);
  sim.key("alt-f");
  CHECK(sim.frame(2) == kArea);
  sim.key("alt-f");
  CHECK(sim.frame(2) == two);
}

TEST_CASE("ssg.tile: a Desktop saved with a layout that no longer exists falls back") {
  Sim sim("bsp");
  sim.world.store.set("ssg.tile", R"({["spaces"]={["d5:1"]={["layout"]="master",["order"]={}}}})");
  sim.load();
  sim.open(1);
  sim.open(2);
  check_tiled(sim);  // bsp, the default here
}

TEST_CASE("ssg.tile: a reload keeps each Desktop's layout and moves nothing") {
  Sim sim("stack");
  sim.open(1);
  sim.open(2);
  sim.key("alt-1");  // bsp on this Desktop
  check_tiled(sim);
  Rect one = sim.frame(1);
  int before = sim.commands;
  sim.load();  // ssg reload: a fresh Lua state, the store kept
  CHECK(sim.commands == before);
  sim.open(3);  // still bsp: the new window takes a tile
  check_tiled(sim);
  CHECK(sim.frame(1) != one);
}

TEST_CASE("ssg.tile: property: random opens, closes, minimizes, swaps and switches keep the screen tiled") {
  for (unsigned seed = 1; seed <= 60; ++seed) {
    CAPTURE(seed);
    std::mt19937 rng(seed);
    auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    Sim sim("bsp");
    WindowId next = 1;
    for (int step = 0; step < 40; ++step) {
      std::vector<WindowId> ids;
      ids.reserve(sim.world.windows.size());
      for (const auto& w : sim.world.windows) ids.push_back(w.id);
      auto any = [&] { return ids[static_cast<std::size_t>(pick(static_cast<int>(ids.size())))]; };
      int action = ids.empty() ? 0 : pick(9);
      CAPTURE(step);
      CAPTURE(action);
      switch (action) {
        case 0:
        case 1: sim.open(next++); break;
        case 2: sim.close(any()); break;
        case 3: {
          WindowId id = any();
          sim.minimize(id, !sim.find(id)->minimized);
          break;
        }
        case 4: {
          WindowId id = any();
          if (sim.find(id)->minimized) break;
          sim.focus(id);
          sim.key(pick(2) ? "alt-h" : "alt-l");
          break;
        }
        case 5: sim.key("alt-1"); break;  // bsp again: rebuilds the tree
        case 6: {
          WindowId id = any();
          if (sim.find(id)->minimized) break;
          sim.focus(id);
          sim.key("alt-g");
          break;
        }
        case 7: sim.key("alt-b"); break;
        default: {
          // A drag of a window by a random amount, let go somewhere.
          WindowId id = any();
          if (sim.find(id)->minimized) break;
          Rect f = sim.frame(id);
          sim.drag(id, {f.x + pick(200) - 100, f.y + pick(200) - 100, f.w, f.h}, 10 + pick(980), 40 + pick(750));
        }
      }
      check_tiled(sim);
      // Arranging is stable: switching to the layout already in use moves
      // nothing a second time.
    }
  }
}

TEST_CASE("ssg.tile: custom layouts preserve custom trees, sparse tables, cached rects and overrides") {
  Sim sim("bsp", R"(
local shared_rect = { x = 0, y = 30, w = 500, h = 400 }
tile.layouts.custom = {
  add = function(ws, id)
    ws.tree = { kind = "custom", tag = id }
    ws.sparse = { [1] = "a", [3] = "c", [4] = "d", note = "keep" }
    ws.extra = 42
  end,
  remove = function() end,
  arrange = function(_, ids)
    local out = {}
    for id in pairs(ids) do out[id] = shared_rect end
    return out
  end,
  swap = function() end,
  grow = function() end,
  resize = function() end,
}
ssg.bind("alt-9", function() tile.layout("custom") end)
ssg.bind("alt-8", function()
  -- Verify shared_rect was not mutated by compute() during a drag.
  assert(shared_rect.x == 0 and shared_rect.y == 30 and shared_rect.w == 500 and shared_rect.h == 400,
         "shared_rect mutated")
end)
)");
  sim.open(1);
  sim.open(2);
  sim.key("alt-9");
  sim.open(3);  // calls custom.add, populates custom ws.tree, ws.sparse, ws.extra and calls save()
  // Trigger on_changed -> compute() with shared_rect returned for all windows.
  sim.drag(1, {10, 40, 480, 380}, 100, 100);
  sim.key("alt-8");
  // Reload while on custom layout: custom tree and sparse table with hole+named key must round-trip.
  CHECK(sim.world.store.at("ssg.tile").find("custom") != std::string::npos);
  CHECK(sim.world.store.at("ssg.tile").find("note") != std::string::npos);
  sim.load();
  // Switch back to bsp and reload: extension fields (ws.extra, ws.sparse) must survive.
  sim.key("alt-1");
  CHECK(sim.world.store.at("ssg.tile").find(R"(["extra"]=42)") != std::string::npos);
  CHECK(sim.world.store.at("ssg.tile").find("note") != std::string::npos);
  sim.load();
  sim.key("alt-1");
  CHECK(sim.world.store.at("ssg.tile").find(R"(["extra"]=42)") != std::string::npos);
  CHECK(sim.world.store.at("ssg.tile").find(R"(["note"]="keep")") != std::string::npos);

  // Overriding built-in stack or bsp arrange callbacks must be honored.
  Sim custom_stack("stack", R"(
local orig = tile.layouts.stack.arrange
tile.layouts.stack.arrange = function(ws, ids, area)
  local out = orig(ws, ids, area)
  for id in pairs(out) do out[id] = { x = area.x, y = area.y, w = 320, h = 240 } end
  return out
end
)");
  custom_stack.open(1);
  CHECK(custom_stack.frame(1).w == doctest::Approx(310));
  CHECK(custom_stack.frame(1).h == doctest::Approx(230));

  Sim custom_bsp("bsp", R"(
local orig = tile.layouts.bsp.arrange
tile.layouts.bsp.arrange = function(ws, ids, area)
  local out = orig(ws, ids, area)
  for id in pairs(out) do out[id] = { x = area.x, y = area.y, w = 420, h = 320 } end
  return out
end
)");
  custom_bsp.open(1);
  CHECK(custom_bsp.frame(1).w == doctest::Approx(410));
  CHECK(custom_bsp.frame(1).h == doctest::Approx(310));
}

TEST_CASE("ssg.tile: minimums constrain the split without rewriting its requested ratio") {
  Sim sim("bsp");
  sim.open(1);
  sim.find(1)->min_w = 600;
  sim.open(2);
  CHECK(sim.frame(1) == Rect{10, 40, 600, 750});
  CHECK(sim.frame(2) == Rect{620, 40, 370, 750});
  check_tiled(sim);
  auto before = sim.commands;
  for (int i = 0; i < 10; ++i) sim.run(sim.hook(kWindowState), WindowId{1});
  CHECK(sim.commands == before + 10);  // saves only, no more writes
  sim.find(2)->min_w = 500;
  sim.run(sim.hook(kWindowState), WindowId{2});
  CHECK(sim.frame(1) == kArea);
  CHECK(sim.frame(2) == kArea);  // no feasible split, both reachable
  sim.find(1)->min_w = sim.find(2)->min_w = 0;
  sim.run(sim.hook(kWindowState), WindowId{1});
  CHECK(sim.frame(1).w == 485);
  CHECK(sim.frame(2).w == 485);
}

TEST_CASE("ssg.tile: nested BSP minimums, maximums and visibility") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.open(3);
  sim.find(3)->min_w = 630;
  sim.find(3)->min_h = 410;
  sim.run(sim.hook(kWindowState), WindowId{3});
  CHECK(sim.frame(3).w == 630);
  CHECK(sim.frame(3).h == 410);
  check_tiled(sim);
  sim.minimize(3, true);
  CHECK(sim.frame(1).w == 485);
  sim.find(1)->max_w = 400;
  sim.find(1)->max_h = 220;
  sim.run(sim.hook(kWindowState), WindowId{1});
  CHECK(sim.frame(1).w == 400);
  CHECK(sim.frame(1).h == 220);
}

TEST_CASE("ssg.tile: BSP groups raise without resizing, survive reload and ungroup") {
  Sim sim("bsp", R"(
ssg.bind("alt-e", function()
  local info = tile.explain(ssg.focused().id)
  assert(info.mode == "tile" and info.layout == "bsp" and #info.group == 2)
  assert(info.group[1] == 1 and info.group[2] == 2)
  info.group[1] = 999 -- callers get a copy
end)
)");
  sim.open(1);
  sim.open(2);
  sim.key("alt-c");
  CHECK(sim.frame(1) == kArea);
  CHECK(sim.frame(2) == kArea);
  sim.load();
  sim.key("alt-e");
  auto before = sim.commands;
  sim.key("alt-n");
  CHECK(sim.world.focused[kApp] == 1);
  sim.key("alt-p");
  CHECK(sim.world.focused[kApp] == 2);
  CHECK(sim.commands == before + 2);
  sim.open(3);
  CHECK(sim.frame(1) == sim.frame(2));
  CHECK_FALSE(overlap(sim.frame(2), sim.frame(3)));
  sim.minimize(1, true);
  sim.focus(2);
  before = sim.commands;
  sim.key("alt-n");
  CHECK(sim.commands == before);
  sim.minimize(1, false);
  sim.key("alt-v");
  check_tiled(sim);
  sim.key("alt-u");
  CHECK(sim.frame(1) == sim.frame(2));
  sim.key("alt-r");
  check_tiled(sim);
}

TEST_CASE("ssg.tile: a group survives closure of its representative and follows an adjacent move") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-c");
  sim.open(3);
  sim.focus(2);
  sim.key("alt-l");
  CHECK(sim.frame(2) == sim.frame(1));
  CHECK(sim.frame(3).x == 10);
  sim.close(1);
  check_tiled(sim);
  sim.close(2);
  CHECK(sim.frame(3) == kArea);
  CHECK(sim.world.store.at("ssg.tile").find("tabs") == std::string::npos);
}

TEST_CASE("ssg.tile: directional focus skips a differently sized member of the same group") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-c");
  sim.find(2)->max_w = 200;
  sim.open(3);
  sim.focus(2);
  REQUIRE(sim.frame(2).w < sim.frame(1).w);
  sim.key("alt-shift-l");
  CHECK(sim.world.focused[kApp] == 3);
}

TEST_CASE("ssg.tile: property: groups and history survive changes of membership, visibility and focus") {
  for (unsigned seed = 1; seed <= 8; ++seed) {
    CAPTURE(seed);
    Sim sim("bsp", R"(
ssg.bind("alt-e", function()
  local windows, ids = ssg.windows(), {}
  for _, w in ipairs(windows) do ids[w.id] = w end
  for _, w in ipairs(windows) do
    local group = tile.explain(w.id).group
    local seen = {}
    for _, id in ipairs(group or {}) do
      assert(ids[id] and not seen[id])
      seen[id] = true
      local other = tile.explain(id).group
      assert(#other == #group and other[1] == group[1])
      if not w.minimized and not ids[id].minimized then
        local a, b = w.frame, ids[id].frame
        assert(a.x == b.x and a.y == b.y and a.w == b.w and a.h == b.h)
      end
    end
    assert(not group or seen[w.id])
  end
end)
)");
    std::mt19937 rng(seed);
    WindowId next = 1;
    constexpr std::string_view keys[] = {"alt-c", "alt-v", "alt-g", "alt-l", "alt-h", "alt-u", "alt-r", "alt-b"};
    for (int step = 0; step < 40; ++step) {
      CAPTURE(step);
      auto& windows = sim.world.windows;
      const auto action = rng() % 13;
      if (windows.size() < 3 || (action == 0 && windows.size() < 8)) {
        sim.open(next++);
      } else {
        const auto& w = windows[rng() % windows.size()];
        if (action == 1) {
          sim.close(w.id);
        } else if (action == 2) {
          sim.load();
        } else if (action == 3 || w.minimized) {
          sim.minimize(w.id, !w.minimized);
        } else {
          sim.focus(w.id);
          sim.key(keys[rng() % std::size(keys)]);
        }
      }
      sim.key("alt-e");
      for (auto& w : windows) {
        if (!w.minimized) CHECK(inside(w.frame, kArea));
      }
    }
  }
}

TEST_CASE("ssg.tile: undo and redo preserve BSP, floating, zoom and stack state") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  auto initial = sim.frame(2);
  sim.key("alt-g");
  auto grown = sim.frame(2);
  CHECK(grown != initial);
  sim.key("alt-f");
  sim.key("alt-u");
  CHECK(sim.frame(2) == grown);
  sim.key("alt-u");
  CHECK(sim.frame(2) == initial);
  sim.key("alt-r");
  CHECK(sim.frame(2) == grown);
  sim.key("alt-space");
  CHECK(sim.frame(1) == kArea);
  sim.key("alt-r");  // new action cleared redo
  CHECK(sim.frame(1) == kArea);
  sim.key("alt-u");
  CHECK(sim.frame(2) == grown);
  check_tiled(sim);
  sim.key("alt-3");
  CHECK(sim.frame(1) == kArea);
  sim.key("alt-h");
  CHECK(sim.frame(2) == Rect{10, 40, 485, 750});
  sim.key("alt-u");
  CHECK(sim.frame(2) == kArea);
  sim.key("alt-u");
  CHECK(sim.frame(2) == grown);
  check_tiled(sim);
}

TEST_CASE("ssg.tile: history is bounded and refuses to resize newly admitted windows") {
  Sim sim("bsp", "", "history=1");
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  auto grown = sim.frame(2);
  sim.key("alt-b");
  sim.key("alt-u");
  sim.key("alt-u");
  CHECK(sim.frame(2) == grown);
  sim.key("alt-b");
  sim.close(2);
  sim.open(2);
  sim.find(2)->generation = 99;
  int before = sim.commands;
  sim.key("alt-u");
  CHECK(sim.commands == before);
  check_tiled(sim);
}

TEST_CASE("ssg.tile: undoing a manual snap or zoom restores only the floating app's frame") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2, 2);
  auto initial = sim.frame(2);
  sim.key("alt-h");
  auto snapped = sim.frame(2);
  CHECK(snapped != initial);
  sim.key("alt-f");
  CHECK(sim.frame(2) == kArea);
  sim.key("alt-u");
  CHECK(sim.frame(2) == snapped);
  sim.key("alt-u");
  CHECK(sim.frame(2) == initial);
  sim.key("alt-r");
  sim.key("alt-r");
  CHECK(sim.frame(2) == kArea);
  sim.key("alt-f");
  CHECK(sim.frame(2) == snapped);
  CHECK(sim.frame(1) == kArea);
}

TEST_CASE("ssg.tile: undo on one display leaves another display untouched and skips closed ids") {
  Sim sim("bsp");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  sim.open(3, kApp, {1200, 200, 300, 300});
  sim.open(4, kApp, {1200, 200, 300, 300});
  sim.key("alt-g");
  auto second = sim.frame(4);
  sim.focus(1);
  sim.key("alt-u");
  CHECK(sim.frame(1).w == 485);
  CHECK(sim.frame(4) == second);
  sim.close(4);
  sim.focus(3);
  sim.key("alt-u");
  CHECK(sim.frame(3).w == 980);
  CHECK(sim.world.windows.size() == 3);
}

TEST_CASE("ssg.tile: undo and redo share one bounded history across displays") {
  Sim sim("bsp", "", "history=1");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  sim.key("alt-u");
  sim.open(3, kApp, {1200, 200, 300, 300});
  sim.open(4, kApp, {1200, 200, 300, 300});
  sim.key("alt-g");
  sim.focus(2);
  sim.key("alt-r");  // evicted by the edit on display 2
  CHECK(sim.frame(2).w == 485);
  sim.focus(4);
  sim.key("alt-u");
  CHECK(sim.frame(4).w == 485);
}

TEST_CASE("ssg.tile: discrete scroll keeps all columns inside the display") {
  Sim sim("scroll");
  for (WindowId id = 1; id <= 6; ++id) sim.open(id);
  CHECK(sim.frame(6).x == 505);
  for (WindowId id = 1; id <= 5; ++id) CHECK(sim.frame(id).x == 10);
  sim.key("alt-s");
  CHECK(sim.world.focused[kApp] == 5);
  sim.key("alt-s");
  CHECK(sim.world.focused[kApp] == 4);
  CHECK(sim.frame(4).x == 10);
  CHECK(sim.frame(5).x == 505);
  for (const auto& w : sim.world.windows) CHECK(inside(w.frame, kArea));
  sim.key("alt-shift-l");
  CHECK(sim.world.focused[kApp] == 5);
  sim.minimize(6, true);
  sim.key("alt-shift-l");
  CHECK(sim.world.focused[kApp] == 1);
  sim.find(4)->min_w = 600;  // too wide for two columns, even while in the overflow
  sim.run(sim.hook(kWindowState), WindowId{4});
  for (const auto& w : sim.world.windows) {
    if (!w.minimized) CHECK(w.frame == kArea);
  }
  sim.minimize(4, true);
  CHECK(sim.frame(1).w == 485);
}

TEST_CASE("ssg.tile: UUID display defaults, collisions and single-window sizing") {
  Sim sim("stack", "", R"(displays = { ["studio"] = { layout="bsp", single={width=0.75,max_width=700} } })");
  sim.world.screens.front().uuid = "studio";
  sim.open(1);
  CHECK(sim.frame(1) == Rect{150, 40, 700, 750});
  sim.open(2);
  check_tiled(sim);
  sim.key("alt-g");
  auto right = sim.frame(2);
  sim.world.screens.front().id = 21;
  sim.load();
  sim.minimize(2, true);
  CHECK(sim.frame(1).w == 700);
  sim.find(1)->max_w = 400;
  sim.run(sim.hook(kWindowState), WindowId{1});
  CHECK(sim.frame(1) == Rect{300, 40, 400, 750});
  sim.find(1)->max_w = 0;
  sim.minimize(2, false);
  CHECK(sim.frame(2) == right);
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop, "studio"});
  sim.open(3, kApp, {1200, 200, 300, 300});
  CHECK(sim.frame(3).w == 980);  // ambiguous UUID, no display override
}

TEST_CASE("ssg.tile: first matching rule wins and ignored windows are hands-off") {
  Sim sim("bsp", R"(
ssg.bind("alt-e", function()
  local a, b = tile.explain(1), tile.explain(2)
  assert(a.mode=="ignore" and a.rule==1 and a.reason=="rule")
  assert(b.mode=="float" and b.rule==2)
  assert(not tile.explain(999))
end)
)",
          R"(rules={
  {app="a.b", title="^Preview", mode="ignore"},
  {subrole="AXFixture", mode="float"}
})");
  sim.existing(1);
  sim.existing(2);
  sim.find(1)->title = "Preview 1";
  sim.find(1)->subrole = sim.find(2)->subrole = "AXFixture";
  sim.run(sim.hook(kWindowCreated), WindowId{1});
  sim.run(sim.hook(kWindowCreated), WindowId{2});
  sim.focus(1);
  sim.key("alt-h");
  sim.key("alt-f");
  sim.key("alt-e");
  CHECK(sim.commands == 0);
  sim.open(3);
  CHECK(sim.frame(3) == kArea);
  CHECK(sim.frame(1).w == 300);
  CHECK(sim.frame(2).w == 300);
}

TEST_CASE("ssg.tile: an infeasible nested split stacks only the constrained branch") {
  Sim sim("bsp");
  for (WindowId id : {1, 2, 3}) sim.existing(id);
  sim.world.store.set("ssg.tile", R"({spaces={["d5:1"]={layout="bsp",order={1,2,3},
      tree={dir="h",ratio=0.5,a={id=1},b={dir="h",ratio=0.5,a={id=2},b={id=3}}}}}})");
  sim.load();
  sim.find(1)->min_w = 200;
  for (double minimum : {400, 500}) {
    sim.find(2)->min_w = sim.find(3)->min_w = minimum;
    sim.run(sim.hook(kWindowState), WindowId{2});
    CHECK(sim.frame(2).w >= minimum);
    CHECK(sim.frame(2) == sim.frame(3));
    CHECK_FALSE(overlap(sim.frame(1), sim.frame(2)));
    CHECK(sim.frame(1).w >= 200);
  }
  sim.find(2)->min_w = sim.find(3)->min_w = 0;
  sim.run(sim.hook(kWindowState), WindowId{2});
  check_tiled(sim);
  CHECK(sim.frame(1).w == 485);
}

TEST_CASE("ssg.tile: a same-Space drag reflows both displays without a synthetic undo step") {
  Sim sim("bsp");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  sim.open(1);
  sim.open(2);
  sim.drag(2, {1200, 40, 485, 750}, 1300, 80);
  CHECK(sim.frame(1) == kArea);
  CHECK(sim.frame(2) == Rect{1010, 40, 980, 750});
  sim.open(3);
  sim.drag(3, {1200, 40, 485, 750}, 1300, 80);
  CHECK(sim.frame(1) == kArea);
  CHECK(sim.frame(2) == Rect{1010, 40, 485, 750});
  CHECK(sim.frame(3) == Rect{1505, 40, 485, 750});
  int before = sim.commands;
  sim.key("alt-u");
  CHECK(sim.commands == before);
}

TEST_CASE("ssg.tile: Stack fits the destination display when the main display changes") {
  Sim sim("stack");
  sim.world.screens = {{1, "Laptop", {0, 0, 1728, 1117}, {0, 33, 1728, 1084}, kDesktop, "laptop"}};
  sim.load();
  sim.open(1);
  REQUIRE(sim.frame(1) == Rect{10, 43, 1708, 1064});
  sim.open(2);
  const auto before = config::lifetimes(sim.world);

  // The external screen takes over the old origin. macOS clips the height
  // of the first window, keeping the laptop width and the same Desktop.
  sim.world.screens = {{2, "External", {0, 0, 1920, 1080}, {0, 30, 1920, 1050}, kDesktop, "external"},
                       {1, "Laptop", {-1728, 0, 1728, 1117}, {-1728, 33, 1728, 1084}, 335, "laptop"}};
  sim.find(1)->frame = sim.world.homes[1] = {10, 30, 1708, 1050};
  sim.find(2)->space = 335;
  sim.find(2)->frame = {-1718, 43, 1708, 1064};
  SUBCASE("settled display change") {
    sim.run(sim.hook(kScreenChanged));
    sim.apply(sim.lua.reconcile(sim.world));
  }
  SUBCASE("display change while paused") {
    sim.apply(sim.lua.reconcile(sim.world, &before));
  }
  CHECK(sim.frame(1) == Rect{10, 40, 1900, 1030});
  CHECK(sim.world.homes[1] == sim.frame(1));
  CHECK(sim.frame(2) == Rect{-1718, 43, 1708, 1064});
  CHECK(sim.world.homes[2] == sim.frame(2));
  auto commands = sim.commands;
  sim.apply(sim.lua.reconcile(sim.world));
  CHECK(sim.commands == commands);
}

TEST_CASE("ssg.tile: a Stack transfer across separate Spaces fits only the arriving windows") {
  Sim sim("stack");
  sim.world.screens.push_back({2, "Left", {-1400, 0, 1400, 900}, {-1400, 25, 1400, 875}, 6});
  sim.load();
  sim.open(1);
  sim.open(2);
  sim.open(3);
  sim.find(3)->space = 6;
  sim.find(3)->frame = {-1200, 40, 980, 750};
  sim.run(sim.hook(kWindowState), 3);
  sim.key("alt-h");
  const auto snap = sim.frame(3);
  for (WindowId id : {1, 2}) {
    sim.find(id)->space = 6;
    sim.find(id)->frame = {-1200, 40, 980, 750};
  }
  SUBCASE("one app reports both moves in a batch") {
    sim.run(sim.hook(kWindowState), 1, std::nullopt, {17, 1, 2});
    sim.run(sim.hook(kWindowState), 2, std::nullopt, {17, 2, 2});
  }
  SUBCASE("a display refresh discovers the moves") {
    sim.apply(sim.lua.reconcile(sim.world));
  }
  SUBCASE("the drag release sees the same snapshot as the state hook") {
    for (WindowId id : {1, 2}) {
      auto state = sim.lua.call(sim.hook(kWindowState), sim.world, std::chrono::milliseconds(500), id);
      auto release = sim.lua.call(sim.hook(kWindowChanged), sim.world, std::chrono::milliseconds(500), id);
      sim.apply(state);
      sim.apply(release);
    }
  }
  for (WindowId id : {1, 2}) {
    CHECK(sim.frame(id) == Rect{-1390, 35, 1380, 855});
    CHECK(sim.world.homes[id] == sim.frame(id));
  }
  CHECK(sim.frame(3) == snap);
}

TEST_CASE("ssg.tile: a changed display fits old full Stack homes but leaves custom frames alone") {
  Sim sim("stack");
  // Already open at startup, with no layout membership.
  sim.existing(1);
  sim.find(1)->frame = sim.world.homes[1] = kArea;
  sim.existing(2);
  const auto custom = sim.frame(2);
  sim.existing(3);
  sim.find(3)->pid = 2;  // floating app
  sim.find(3)->frame = sim.world.homes[3] = kArea;
  sim.existing(4);
  sim.find(4)->minimized = true;
  sim.find(4)->frame = sim.world.homes[4] = kArea;
  sim.apply(sim.lua.reconcile(sim.world));
  REQUIRE(sim.commands == 0);
  SUBCASE("another monitor takes over the same origin and Desktop") {
    sim.world.screens = {{2, "New main", {0, 0, 1400, 900}, {0, 25, 1400, 875}, kDesktop},
                         {1, "Laptop", {-1000, 0, 1000, 800}, {-1000, 30, 1000, 770}, 6}};
  }
  SUBCASE("the same display changes resolution") {
    sim.world.screens = {{1, "Laptop", {0, 0, 1400, 900}, {0, 25, 1400, 875}, kDesktop}};
  }
  sim.run(sim.hook(kScreenChanged));
  sim.apply(sim.lua.reconcile(sim.world));
  CHECK(sim.frame(1) == Rect{10, 35, 1380, 855});
  CHECK(sim.frame(2) == custom);
  CHECK(sim.frame(3) == kArea);
  CHECK(sim.frame(4) == kArea);
}

TEST_CASE("ssg.tile: a drag within a group never swaps with a tabmate or consumes undo") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-c");
  sim.drag(2, {22, 45, 980, 750}, 150, 80);
  CHECK(sim.world.store.at("ssg.tile").find("order={1,2,") != std::string::npos);
  sim.key("alt-u");
  check_tiled(sim);
}

TEST_CASE("ssg.tile: a scroll creation batch preserves sparse window order and the last anchor") {
  Sim sim("scroll");
  for (WindowId id : {911, 2, 33, 4}) sim.existing(id);
  sim.focus(4);
  std::size_t index = 0;
  std::map<WindowId, double> x;
  for (WindowId id : {911, 2, 33, 4}) {
    auto out = sim.lua.call(sim.hook(kWindowCreated), sim.world, std::chrono::milliseconds(500), id, std::nullopt,
                            config::Batch{55, ++index, 4});
    REQUIRE_MESSAGE(out, out.error());
    if (index < 4) CHECK(out->empty());
    for (const auto& cmd : *out) {
      if (const auto* frame = std::get_if<WindowFrame>(&cmd)) x[frame->id] = frame->x;
      if (const auto* save = std::get_if<StoreSet>(&cmd)) sim.world.store.set(save->key, save->value);
    }
  }
  CHECK(sim.world.store.at("ssg.tile").find("order={911,2,33,4,") != std::string::npos);
  CHECK(x.size() == 4);
  CHECK(x[4] == 505);
  CHECK(x[33] == 10);
}

TEST_CASE("ssg.tile: stack relaxes single sizing on open or restore without replacing a manual snap") {
  Sim sim("stack", "", "single={max_width=700}");
  sim.open(1);
  CHECK(sim.frame(1).w == 700);
  sim.load();
  sim.open(2);
  CHECK(sim.frame(1) == kArea);
  sim.minimize(2, true);
  CHECK(sim.frame(1).w == 700);
  sim.minimize(2, false);
  CHECK(sim.frame(1) == kArea);
  sim.focus(1);
  sim.key("alt-h");
  auto snapped = sim.frame(1);
  sim.minimize(2, true);
  CHECK(sim.frame(1) == snapped);
  sim.minimize(2, false);
  CHECK(sim.frame(1) == snapped);
  sim.open(3);
  CHECK(sim.frame(1) == snapped);
}

TEST_CASE("ssg.tile: a temporarily blocked undo can be retried") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  auto grown = sim.frame(2);
  sim.dock_height(88);
  sim.key("alt-u");
  CHECK(sim.frame(2) == grown);
  sim.dock_height(0);
  sim.open(3);
  int before = sim.commands;
  sim.key("alt-u");
  CHECK(sim.commands == before);
  sim.close(3);
  sim.focus(2);
  sim.key("alt-u");
  CHECK(sim.frame(2).w == 485);

  sim.key("alt-3");
  sim.key("alt-h");
  sim.minimize(2, true);
  sim.key("alt-u");
  sim.minimize(2, false);
  sim.key("alt-u");
  CHECK(sim.frame(2) == kArea);
}

TEST_CASE("ssg.tile: history replay removes an old membership on another display") {
  Sim sim("stack");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  constexpr WindowId id = 74235;
  sim.open(1);
  sim.open(id);
  sim.key("alt-1");
  sim.find(id)->frame.x += 1000;
  sim.key("alt-tab");
  sim.find(id)->frame.x -= 1000;
  sim.focus(1);
  sim.key("alt-u");
  const auto& saved = sim.world.store.at("ssg.tile");
  REQUIRE(saved.find("74235") != std::string::npos);
  CHECK(saved.find("74235") == saved.rfind("74235"));
  CHECK(sim.frame(id) == kArea);
}

TEST_CASE("ssg.tile: 32-step undo and redo round-trip preserves exact frames and order on medium BSP") {
  Sim sim("bsp");
  constexpr std::size_t count = 36;
  for (WindowId i = 0; i < count; ++i) sim.open(1001 + i * 17);
  auto snapshot = [&] {
    std::map<WindowId, Rect> frames;
    for (const auto& w : sim.world.windows) frames[w.id] = w.frame;
    const auto& saved = sim.world.store.at("ssg.tile");
    auto pos = saved.find("order={");
    REQUIRE(pos != std::string::npos);
    auto end = saved.find('}', pos);
    REQUIRE(end != std::string::npos);
    return std::pair{std::move(frames), saved.substr(pos, end - pos + 1)};
  };
  std::vector<decltype(snapshot())> history{snapshot()};
  constexpr std::string_view edits[] = {"alt-g", "alt-l", "alt-f", "alt-f", "alt-space", "alt-space", "alt-h", "alt-b"};
  for (std::size_t iter = 0; history.size() <= 32; ++iter) {
    REQUIRE(iter < 200);
    auto step = history.size() - 1;
    auto index = step % std::size(edits);
    // Float the first, last and intermediate entries. Keep focus to unfloat.
    if (index == 4)
      sim.focus(sim.world.windows[step == 4 ? 0 : (step == 12 ? count - 1 : step)].id);
    else if (index != 5 && index != 7)
      sim.focus(sim.world.windows[(iter * 5) % count].id);
    auto before = sim.commands;
    sim.key(edits[index]);
    if (sim.commands > before) history.push_back(snapshot());  // moves at the edge can be no-ops
  }
  for (std::size_t step = 32; step > 0; --step) {
    CAPTURE(step);
    sim.key("alt-u");
    CHECK(snapshot() == history[step - 1]);
  }
  for (std::size_t step = 1; step <= 32; ++step) {
    CAPTURE(step);
    sim.key("alt-r");
    CHECK(snapshot() == history[step]);
  }
  for (int i = 0; i < 10; ++i) sim.key("alt-u");
  CHECK(snapshot() == history[22]);
  sim.focus(sim.world.windows[0].id);
  sim.key("alt-g");
  auto branched = snapshot();
  sim.key("alt-r");
  CHECK(snapshot() == branched);
  sim.key("alt-u");
  CHECK(snapshot() == history[22]);
}

TEST_CASE("ssg.tile: ungrouping the group representative and corner-resizing round-trip through undo and redo") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.open(3);
  sim.open(4);
  check_tiled(sim);

  // Drag window 1's bottom-right corner to adjust both horizontal and vertical splits at once.
  Rect before_resize_1 = sim.frame(1);
  Rect before_resize_2 = sim.frame(2);
  Rect before_resize_3 = sim.frame(3);
  Rect before_resize_4 = sim.frame(4);
  sim.drag(1, {before_resize_1.x, before_resize_1.y, before_resize_1.w + 80, before_resize_1.h + 60},
           before_resize_1.x + before_resize_1.w + 80, before_resize_1.y + before_resize_1.h + 60);
  check_tiled(sim);
  Rect after_resize_1 = sim.frame(1);
  CHECK(after_resize_1.w != before_resize_1.w);
  CHECK(after_resize_1.h != before_resize_1.h);
  sim.key("alt-u");
  CHECK(sim.frame(1) == before_resize_1);
  CHECK(sim.frame(2) == before_resize_2);
  CHECK(sim.frame(3) == before_resize_3);
  CHECK(sim.frame(4) == before_resize_4);
  sim.key("alt-r");
  CHECK(sim.frame(1) == after_resize_1);

  // Group window 2 into window 1, then focus the representative (window 1) and ungroup it.
  sim.focus(2);
  sim.key("alt-c");
  REQUIRE(sim.frame(1) == sim.frame(2));
  Rect grouped_1 = sim.frame(1);
  sim.focus(1);
  sim.key("alt-v");
  CHECK_FALSE(overlap(sim.frame(1), sim.frame(2)));
  check_tiled(sim);
  Rect ungrouped_1 = sim.frame(1);
  Rect ungrouped_2 = sim.frame(2);

  // Undo restores the group; redo restores the split without mutating shared group leaves.
  sim.key("alt-u");
  CHECK(sim.frame(1) == grouped_1);
  CHECK(sim.frame(2) == grouped_1);
  sim.key("alt-r");
  CHECK(sim.frame(1) == ungrouped_1);
  CHECK(sim.frame(2) == ungrouped_2);
}

TEST_CASE("ssg.tile: history pruning of closed windows leaves earlier shared checkpoints intact") {
  Sim sim("bsp");
  for (WindowId id = 1; id <= 24; ++id) sim.open(id);
  sim.focus(1);
  sim.key("alt-g");
  sim.focus(2);
  sim.key("alt-l");
  sim.focus(3);
  sim.key("alt-g");
  // Close a window that existed in all three checkpoints, then undo across all three.
  sim.close(10);
  check_tiled(sim);
  sim.focus(1);
  sim.key("alt-u");
  check_tiled(sim);
  sim.key("alt-u");
  check_tiled(sim);
  sim.key("alt-u");
  check_tiled(sim);
  // Redo back through all three steps and confirm no closed id leaks back into store.
  for (int i = 0; i < 3; ++i) {
    sim.key("alt-r");
    check_tiled(sim);
  }
  const auto& saved = sim.world.store.at("ssg.tile");
  CHECK(saved.find("id=10}") == std::string::npos);
}

TEST_CASE("ssg.tile: bounded live history shares unchanged BSP state without leaking on eviction") {
  Sim sim("bsp", R"(
ssg.bind("alt-m", function()
  collectgarbage("collect")
  collectgarbage("collect")
  ssg.run("store.set", { key = "heap", value = tostring(collectgarbage("count")) })
end)
)");
  constexpr std::size_t count = 128;
  for (WindowId i = 0; i < count; ++i) {
    sim.existing(1010 + i * 101);
    sim.world.windows.back().generation = i + 1;
  }
  sim.focus(sim.world.windows.front().id);
  for (std::size_t i = 0; i < count; ++i)
    sim.run(sim.hook(kWindowCreated), sim.world.windows[i].id, std::nullopt, {1, i + 1, count});
  auto heap_kb = [&]() {
    sim.key("alt-m");
    return std::stod(sim.world.store.at("heap"));
  };
  auto run_edits = [&](std::size_t steps) {
    constexpr std::string_view edits[] = {"alt-g", "alt-l", "alt-f", "alt-f", "alt-h", "alt-b"};
    for (std::size_t i = 0; i < steps; ++i) {
      sim.focus(sim.world.windows[(i * 11) % count].id);
      sim.key(edits[i % std::size(edits)]);
    }
  };
  const double base = heap_kb();
  run_edits(32);
  const double after_32 = heap_kb();
  // Independent copies of the same layout used about 450 KiB for this history.
  CHECK(after_32 - base < 128.0);
  // Evicting multiple full history windows must keep retained heap bounded.
  run_edits(96);
  const double after_128 = heap_kb();
  CHECK(after_128 < after_32 + 64.0);
}

TEST_CASE("ssg.tile: releasing at a tile boundary swaps once and supports undo and redo") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  auto left = sim.frame(1), right = sim.frame(2);
  auto dragged = left;
  dragged.x += 40;
  CHECK_FALSE(sim.status().can_undo);
  sim.drag(1, dragged, right.x, right.y);
  CHECK(sim.frame(1) == right);
  CHECK(sim.frame(2) == left);
  REQUIRE(sim.status().can_undo);
  sim.apply(sim.lua.tile_action("undo", sim.world));
  CHECK(sim.frame(1) == left);
  REQUIRE(sim.status().can_redo);
  sim.apply(sim.lua.tile_action("redo", sim.world));
  CHECK(sim.frame(1) == right);
}

TEST_CASE("ssg.tile: menu status and actions follow the focused display and replay guards") {
  Sim sim("stack");
  sim.world.screens.push_back({2, "Second", {1000, 0, 1000, 800}, {1000, 30, 1000, 770}, kDesktop});
  sim.open(1);
  sim.open(2);
  sim.open(3, kApp, {1100, 100, 400, 300});
  sim.open(4, 2);
  sim.focus(1);
  auto info = sim.status();
  CHECK(info.layout == "stack");
  CHECK(info.managed == 2);
  CHECK(info.display == 1);
  CHECK_FALSE(info.can_undo);
  sim.apply(sim.lua.tile_action("bsp", sim.world));
  CHECK(sim.status().layout == "bsp");
  CHECK(sim.status().can_undo);
  sim.dock_height(80);
  CHECK_FALSE(sim.status().can_undo);
  sim.dock_height(0);
  CHECK(sim.status().can_undo);
  sim.focus(3);
  info = sim.status();
  CHECK(info.layout == "stack");
  CHECK(info.managed == 1);
  CHECK(info.display == 2);
  CHECK_FALSE(info.can_undo);
  sim.apply(sim.lua.tile_action("scroll", sim.world));
  CHECK(sim.status().layout == "scroll");
  sim.focus(1);
  CHECK(sim.status().layout == "bsp");
  sim.apply(sim.lua.tile_action("undo", sim.world));
  CHECK(sim.status().layout == "stack");
  CHECK(sim.status().can_redo);
  CHECK(sim.frame(3) == Rect{1010, 40, 980, 750});
}

TEST_CASE("ssg.tile: resume keeps stack snaps and tiles only new eligible windows") {
  Sim sim("stack");
  sim.open(1);
  sim.key("alt-h");
  const auto snap = sim.frame(1);
  const auto before = config::lifetimes(sim.world);
  sim.existing(2);
  sim.existing(3);
  sim.find(3)->pid = 2;
  sim.apply(sim.lua.reconcile(sim.world, &before));
  CHECK(sim.frame(1) == snap);
  CHECK(sim.frame(2) == kArea);
  CHECK(sim.frame(3) == Rect{200, 200, 300, 300});
  CHECK(sim.status().can_undo);
  sim.apply(sim.lua.tile_action("undo", sim.world));
  CHECK(sim.frame(1) == kArea);
  auto commands = sim.commands;
  sim.apply(sim.lua.reconcile(sim.world));
  CHECK(sim.commands == commands);
}

TEST_CASE("ssg.tile: a reload during pause preserves groups and does not float a recycled id") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-c");
  sim.open(3);
  sim.key("alt-space");
  const auto before = config::lifetimes(sim.world);
  sim.find(3)->generation = 100;
  sim.load();
  sim.apply(sim.lua.reconcile(sim.world, &before));
  CHECK(sim.frame(1) == sim.frame(2));
  CHECK_FALSE(overlap(sim.frame(1), sim.frame(3)));
  CHECK(sim.status().managed == 3);
  CHECK_FALSE(sim.status().can_undo);
  sim.focus(1);
  sim.key("alt-n");
  CHECK(sim.world.focused.at(kApp) == 2);
}

TEST_CASE("ssg.tile: reconciliation preserves off-Desktop membership, ratios and eligible history") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  const auto original = sim.frame(2);
  auto elsewhere = sim.world.windows;
  sim.world.elsewhere = {{1, 0}, {2, 0}};
  sim.world.windows.clear();
  sim.world.screens.front().space = kDesktop + 1;
  sim.existing(3);
  sim.find(3)->space = kDesktop + 1;
  sim.focus(3);
  sim.apply(sim.lua.reconcile(sim.world));
  CHECK(sim.frame(3) == Rect{200, 200, 300, 300});  // unconfigured Desktop
  CHECK_FALSE(sim.status().can_undo);
  sim.world.windows = elsewhere;
  sim.world.elsewhere = {{3, 0}};
  sim.world.screens.front().space = kDesktop;
  sim.focus(2);
  sim.find(2)->frame = kArea;
  sim.apply(sim.lua.reconcile(sim.world));
  CHECK(sim.frame(2) == original);
  CHECK(sim.status().can_undo);
  sim.apply(sim.lua.tile_action("undo", sim.world));
  CHECK(sim.frame(2).w == 485);
}

TEST_CASE("ssg.tile: legacy drag_preview settings leave release swaps intact") {
  for (const char* option : {"drag_preview=false", "drag_preview=true"}) {
    CAPTURE(option);
    Sim sim("bsp", "", option);
    sim.open(1);
    sim.open(2);
    auto left = sim.frame(1), right = sim.frame(2);
    sim.drag(1, {400, 40, left.w, left.h}, 600, 70);
    CHECK(sim.frame(1) == right);
    CHECK(sim.frame(2) == left);
  }
}

TEST_CASE("ssg.tile: a scroll drag swaps visible columns without pulling the viewport along") {
  for (WindowId source : {3, 4}) {
    CAPTURE(source);
    Sim sim("scroll");
    for (WindowId id = 1; id <= 5; ++id) sim.open(id);
    sim.key("alt-s");
    sim.key("alt-s");  // 3 and 4 are visible, 1 and 2 overlap 3, 5 overlaps 4
    auto left = sim.frame(3), right = sim.frame(4);
    WindowId other = source == 3 ? 4 : 3;
    auto expected = sim.frame(other);
    sim.drag(source, expected, expected.x + 50, expected.y + 40);
    CHECK(sim.frame(3) == right);
    CHECK(sim.frame(4) == left);
    sim.key("alt-u");
    CHECK(sim.frame(3) == left);
    CHECK(sim.frame(4) == right);
  }
}

TEST_CASE("ssg.tile: a BSP drop hit-tests the old cell and respects size constraints") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  SUBCASE("a minimum on the source moves the split") {
    sim.find(1)->min_w = 600;
  }
  SUBCASE("a minimum on the target gives the source less room") {
    sim.find(2)->min_w = 600;
  }
  SUBCASE("maximum sizes cap the source inside the destination") {
    sim.find(1)->max_w = 320;
    sim.find(1)->max_h = 300;
  }
  sim.run(sim.hook(kWindowState), WindowId{1});
  auto before = sim.frame(1), hit = sim.frame(2);
  sim.drag(1, {300, 50, before.w, before.h}, hit.x + 50, hit.y + 40);
  CHECK(sim.frame(1) != hit);
  CHECK(sim.frame(1).x > sim.frame(2).x);
  CHECK(sim.frame(1).w == before.w);
  CHECK(sim.frame(1).h == before.h);
}

TEST_CASE("ssg.tile: fractional hit-test boundaries swap into the rounded frame") {
  Sim sim("bsp");
  sim.world.screens.front().visible.w = 1001;
  sim.open(1);
  sim.open(2);
  auto right = sim.frame(2);
  REQUIRE(right.x == 506);
  auto dragged = sim.frame(1);
  dragged.x += 100;
  sim.drag(1, dragged, 505.5, 80);
  CHECK(sim.frame(1) == right);
}

TEST_CASE("ssg.tile: keyboard swaps use the adjacent visible scroll column and keep the viewport") {
  Sim sim("scroll");
  for (WindowId id = 1; id <= 4; ++id) sim.open(id);
  const auto left = sim.frame(3), right = sim.frame(4);
  sim.key("alt-h");
  CHECK(sim.frame(4) == left);
  CHECK(sim.frame(3) == right);
  CHECK(sim.frame(1) == left);
  sim.key("alt-u");
  sim.key("alt-tab");  // cycle from 4 to 1, anchoring 1 at the left
  REQUIRE(sim.world.focused.at(kApp) == 1);
  sim.key("alt-l");
  CHECK(sim.frame(1) == right);
  CHECK(sim.frame(2) == left);
  sim.key("alt-u");
  CHECK(sim.frame(1) == left);
  CHECK(sim.frame(2) == right);
}

TEST_CASE("ssg.tile: drags and resizes while zoomed cannot edit the underlying BSP or history") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  SUBCASE("ungrouped") {}
  SUBCASE("with another group member under the zoomed window") {
    sim.key("alt-c");
    sim.open(3);
    sim.focus(2);
  }
  auto one = sim.frame(1), two = sim.frame(2);
  sim.key("alt-f");
  REQUIRE(sim.frame(2) == kArea);
  auto saved = sim.world.store.at("ssg.tile");
  sim.drag(1, {450, 40, one.w, one.h}, 800, 100);
  CHECK(sim.frame(1) == one);
  CHECK(sim.world.store.at("ssg.tile") == saved);
  sim.drag(2, {150, 40, 840, 750}, 160, 120);
  CHECK(sim.frame(2) == kArea);
  CHECK(sim.world.store.at("ssg.tile") == saved);
  sim.key("alt-u");  // directly undoes the zoom
  CHECK(sim.frame(1) == one);
  CHECK(sim.frame(2) == two);
}

TEST_CASE("ssg.tile: balance leaves untouched stack windows, redo and custom layouts alone") {
  Sim sim("stack");
  sim.existing(1);
  auto initial = sim.frame(1);
  sim.open(2);
  sim.key("alt-h");
  sim.key("alt-u");
  REQUIRE(sim.status().can_redo);
  int before = sim.commands;
  sim.key("alt-b");
  CHECK(sim.commands == before);
  CHECK(sim.frame(1) == initial);
  CHECK(sim.status().can_redo);

  Sim custom("stack", R"(
tile.layouts.custom = {add=function(ws) ws.tree = {kind="custom"} end, arrange=tile.layouts.stack.arrange}
ssg.bind("alt-9", function() tile.layout("custom") end)
)");
  custom.key("alt-9");
  custom.open(1);
  before = custom.commands;
  custom.key("alt-b");
  CHECK(custom.commands == before);
  CHECK_FALSE(custom.world.store.at("ssg.tile").contains("ratio="));
}

TEST_CASE("ssg.tile: floating a suspended window cannot change its membership or issue a frame") {
  Sim sim("bsp");
  sim.open(1);
  sim.open(2);
  sim.key("alt-g");
  auto saved = sim.world.store.at("ssg.tile");
  SUBCASE("fullscreen") {
    sim.find(2)->fullscreen = true;
  }
  SUBCASE("minimized") {
    sim.find(2)->minimized = true;
  }
  SUBCASE("hidden") {
    sim.world.apps.front().hidden = true;
  }
  int before = sim.commands;
  sim.key("alt-space");
  CHECK(sim.commands == before);
  CHECK(sim.world.store.at("ssg.tile") == saved);

  Sim stack("stack");
  stack.open(3);
  stack.key("alt-space");
  stack.find(3)->fullscreen = true;
  before = stack.commands;
  stack.key("alt-space");
  CHECK(stack.commands == before);
}

TEST_CASE("ssg.tile: manual floating reflows automatic single sizing but keeps stack snaps") {
  Sim sim("stack", "", "single={max_width=700}");
  sim.open(1);
  sim.open(2);
  REQUIRE(sim.frame(1) == kArea);
  sim.key("alt-space");
  CHECK(sim.frame(1).w == 700);
  sim.key("alt-space");
  CHECK(sim.frame(1) == kArea);
  sim.focus(1);
  sim.key("alt-h");
  const auto snap = sim.frame(1);
  sim.focus(2);
  sim.key("alt-space");
  CHECK(sim.frame(1) == snap);
  sim.key("alt-space");
  CHECK(sim.frame(1) == snap);
}

TEST_CASE("ssg.tile: a floated single window remembers whether its size was automatic or manual") {
  Sim sim("stack", "", "single={max_width=700}");
  sim.open(1);
  SUBCASE("automatic sizing relaxes after another window opens") {
    sim.key("alt-space");
    sim.open(2);
    sim.focus(1);
    sim.key("alt-space");
    CHECK(sim.frame(1) == kArea);
    CHECK(sim.frame(2) == kArea);
  }
  SUBCASE("a manual snap remains when it is the only window") {
    sim.key("alt-h");
    auto snap = sim.frame(1);
    sim.key("alt-space");
    sim.drag(1, {140, 200, 300, 500}, 180, 220);
    sim.key("alt-space");
    CHECK(sim.frame(1) == snap);
  }
}

TEST_CASE("ssg.tile: a rule or app float takes precedence over an older manual override in explain") {
  Sim sim("bsp");
  sim.open(1);
  sim.key("alt-space");
  CHECK(sim.lua.explain(1, sim.world).value().contains(R"("reason":"manual")"));
  std::ofstream(sim.path) << R"(require("ssg.tile").setup{rules={{app="a.b",mode="float"}}})";
  sim.load();
  CHECK(sim.lua.explain(1, sim.world).value().contains(R"("reason":"rule")"));
  std::ofstream(sim.path) << R"(local tile=require("ssg.tile").setup{float={"a.b"}} ssg.bind("alt-space",tile.float))";
  sim.load();
  CHECK(sim.lua.explain(1, sim.world).value().contains(R"("reason":"app")"));
  int before = sim.commands;
  sim.key("alt-space");
  CHECK(sim.commands == before);
}
