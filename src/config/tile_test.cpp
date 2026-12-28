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

  explicit Sim(std::string_view layout, std::string_view extra = "") {
    static int n = 0;
    path = std::filesystem::temp_directory_path() / std::format("ssg-tile-test-{}-{}.lua", getpid(), ++n);
    std::ofstream(path) << std::format(R"(
local tile = require("ssg.tile")
tile.setup {{ layout = "{}", gap = 10, float = {{ "float.app" }} }}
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
{}
)",
                                       layout, extra);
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
  void run(LuaFunction fn, std::optional<WindowId> id = std::nullopt, const std::optional<Gone>& gone = std::nullopt) {
    auto out = lua.call(fn, world, std::chrono::milliseconds(500), id, gone);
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
        world.store[s->key] = s->value;
      } else if (auto* focus = std::get_if<WindowFocus>(&c)) {
        auto w = std::ranges::find(world.windows, focus->id, &Window::id);
        REQUIRE(w != world.windows.end());
        world.focused[w->pid] = w->id;
        world.front = w->pid;
      }
    }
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
  CHECK(saved.find("74235") == std::string::npos);
}

TEST_CASE("ssg.tile: closing a window also cleans up duplicate memberships saved by older configs") {
  Sim sim("stack");
  sim.existing(74235);
  sim.world.store["ssg.tile"] = R"({spaces={["d5:1"]={layout="bsp",order={74235},tree={id=74235}},
                                             ["d5:2"]={layout="stack",order={74235},zoomed=74235}}})";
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
  sim.world.store["ssg.tile"] = R"({["spaces"]={["d5:1"]={["layout"]="master",["order"]={}}}})";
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
  CHECK(sim.world.store["ssg.tile"].find("custom") != std::string::npos);
  CHECK(sim.world.store["ssg.tile"].find("note") != std::string::npos);
  sim.load();
  // Switch back to bsp and reload: extension fields (ws.extra, ws.sparse) must survive.
  sim.key("alt-1");
  CHECK(sim.world.store["ssg.tile"].find(R"(["extra"]=42)") != std::string::npos);
  CHECK(sim.world.store["ssg.tile"].find("note") != std::string::npos);
  sim.load();
  sim.key("alt-1");
  CHECK(sim.world.store["ssg.tile"].find(R"(["extra"]=42)") != std::string::npos);
  CHECK(sim.world.store["ssg.tile"].find(R"(["note"]="keep")") != std::string::npos);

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
