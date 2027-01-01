#include <doctest/doctest.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <format>

#include "cli/automation.hpp"
#include "core/plan.hpp"

using namespace ssg;

namespace {

State example() {
  State s;
  s.paused = true;
  s.screens = {{2, "Main", {0, 0, 1920, 1080}, {0, 30, 1920, 1050}, 4, "private uuid"},
               {1, "Left", {-1729, 0, 1729, 1117}, {-1729, 33, 1729, 1084}, 5}};
  s.apps = {{1, {"browser", "private path"}}, {2, {"editor", "private path"}}};
  s.windows = {{10, 1, "private title", {20, 30, 800, 640}, true, false, false, 4, 17},
               {20, 2, "private title", {-900, 80, 500, 800}, true, false, false, 5, UINT64_MAX},
               {30, 1, "private title", {10, 80, 500, 600}, true, true, false, 4, 22}};
  s.front = 2;
  s.focused[2] = 20;
  return s;
}

cli::AutomationResult run(const State& s, std::string_view params, bool plan = true) {
  auto reply = proto::parse_reply(proto::state_line("1", s));
  REQUIRE(reply);
  auto state = cli::read_object(reply->result);
  auto args = cli::read_object(params);
  REQUIRE(state);
  REQUIRE(args);
  return cli::space(*state, *args, plan);
}

}  // namespace

TEST_CASE("space filters window metadata without including titles, paths or bindings") {
  auto s = example();
  auto result = run(s, R"({"screen":1,"focused":true,"app":"editor"})", false);
  REQUIRE(result);
  CHECK((*result)["paused"].get_boolean());
  CHECK((*result)["revision"].get<std::uint64_t>() == layout_revision(s));
  CHECK((*result)["screens"].get_array().size() == 1);
  auto& rows = (*result)["windows"].get_array();
  REQUIRE(rows.size() == 1);
  CHECK(rows[0]["screen"].get<std::uint64_t>() == 1);
  CHECK(rows[0]["ref"].get_string() == "20@18446744073709551615");
  CHECK_FALSE(rows[0].contains("title"));
  CHECK_FALSE(result->contains("bindings"));
  CHECK_FALSE(glz::write_json(*result)->contains("private"));
  auto other = run(s, R"({"screen":2,"focused":true})", false);
  REQUIRE(other);
  CHECK((*other)["windows"].empty());
  auto exact = run(s, R"({"ref":"10@17"})", false);
  REQUIRE(exact);
  CHECK((*exact)["windows"].get_array().size() == 1);
  s.windows[0].generation++;
  auto replaced = run(s, R"({"ref":"10@17"})", false);
  REQUIRE(replaced);
  CHECK((*replaced)["windows"].empty());
}

TEST_CASE("space plans target only the listed lifetimes with exact edges and no focus change") {
  auto s = example();
  auto plan = run(s, R"({"targets":["10@17","app=editor"],"screen":1,"gap":10})");
  REQUIRE(plan);
  auto cmd = proto::parse_params("apply", *glz::write_json(*plan));
  REQUIRE(cmd);
  const auto& apply = std::get<Apply>(*cmd);
  CHECK_FALSE(apply.dry_run);
  CHECK_FALSE(apply.focus);
  CHECK(apply.revision == layout_revision(s));
  REQUIRE(apply.frames.size() == 2);
  CHECK(apply.frames[0].id == 10);
  CHECK(apply.frames[0].generation == 17);
  CHECK(apply.frames[1].id == 20);
  CHECK(apply.frames[1].generation == UINT64_MAX);
  CHECK(apply.frames[0].x == -1719);
  CHECK(apply.frames[0].x + apply.frames[0].w + 10 == apply.frames[1].x);
  CHECK(apply.frames[1].x + apply.frames[1].w == -10);
  CHECK(apply.frames[1].y == 43);
  CHECK(apply.frames[1].h == 1064);
  CHECK(prepare_plan(s, apply, {}));
  auto single = run(s, R"({"targets":["app=editor"],"screen":2,"gap":10})");
  REQUIRE(single);
  auto& f = (*single)["frames"].get_array().front();
  CHECK(f["x"].as<int>() == 10);
  CHECK(f["y"].as<int>() == 40);
  CHECK(f["w"].as<int>() == 1900);
  CHECK(f["h"].as<int>() == 1030);
}

TEST_CASE("weighted grids preserve gaps, fill odd widths and restart on each display") {
  auto s = example();
  s.windows[2].minimized = false;
  auto grid = run(s, R"({"screen":1,"targets":["10@17","app=editor","30@22"],"gap":10,"cols":2,"weights":[3,2]})");
  REQUIRE(grid);
  const auto& frames = (*grid)["frames"].get_array();
  REQUIRE(frames.size() == 3);
  CHECK(frames[0]["w"].as<int>() == 1019);
  CHECK(frames[1]["x"].as<int>() == -690);
  CHECK(frames[1]["w"].as<int>() == 680);
  CHECK(frames[2]["x"].as<int>() == -1719);
  CHECK(frames[2]["w"].as<int>() == 1709);
  CHECK(frames[2]["y"].as<int>() == 580);
  auto duplicate = run(s, R"({"screen":1,"targets":["10@17"],"also":[{"screen":2,"targets":["10@17"]}]})");
  REQUIRE_FALSE(duplicate);
  CHECK(duplicate.error().code == "duplicate_window");
  auto short_weights = run(s, R"({"screen":1,"targets":["10@17","30@22"],"weights":[1]})");
  REQUIRE_FALSE(short_weights);
  CHECK(short_weights.error().code == "invalid_plan");
}

TEST_CASE("space refuses stale, ambiguous, blocked or duplicate selections as a whole") {
  auto s = example();
  auto check = [&](std::string_view params, std::string_view code) {
    CAPTURE(params);
    auto result = run(s, params);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == code);
  };
  check(R"({"screen":2,"targets":["app=browser"]})", "ambiguous_window");
  check(R"({"screen":2,"targets":["app=missing"]})", "no_window");
  check(R"({"screen":2,"targets":["10@16"]})", "stale_window");
  check(R"({"screen":2,"targets":["10@17"],"revision":123})", "stale_revision");
  check(R"({"screen":2,"targets":["10@17","30@22"]})", "window_state");
  check(R"({"screen":2,"targets":["10@17","10@17"]})", "duplicate_window");
  check(R"({"screen":3,"targets":["10@17"]})", "no_screen");
  check(R"({"screen":1,"targets":["10@17"],"gap":1000})", "size_constraint");
  s.windows[0].space = 98;
  check(R"({"screen":2,"targets":["10@17"]})", "window_state");
}

TEST_CASE("space planning only sends a guarded dry run to the daemon and returns its errors") {
  const auto path = (std::filesystem::temp_directory_path() / std::format("ssg-space-{}.sock", getpid())).string();
  const auto s = example();
  std::atomic<ipc::Server*> target = nullptr;
  std::atomic<int> previews{0};
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    auto send = [&](std::string line) { target.load()->send(client, std::move(line)); };
    if (std::holds_alternative<QueryState>(request.command)) return send(proto::state_line(request.id, s));
    if (auto* p = std::get_if<Apply>(&request.command);
        p && p->dry_run && !p->focus && p->revision == layout_revision(s)) {
      if (++previews == 1) return send(proto::reply_line(request.id, Applied{p->revision, true}));
      return send(proto::error_line(request.id, proto::kCommandFailed, "window moved", "stale_revision"));
    }
    send(proto::error_line(request.id, proto::kInvalidParams, "unexpected command"));
  });
  REQUIRE(server);
  target.store(server->get());
  auto params = cli::read_object(R"({"screen":2,"targets":["10@17"]})");
  REQUIRE(params);
  auto result = cli::invoke_at(path, "tile", *params);
  REQUIRE(result);
  CHECK_FALSE(result->contains("dry_run"));
  CHECK(previews.load() == 1);
  auto changed = cli::invoke_at(path, "tile", *params);
  REQUIRE_FALSE(changed);
  CHECK(changed.error().code == "stale_revision");
}

TEST_CASE("window references require an exact positive generation and native id") {
  auto ref = cli::window_ref("42@18446744073709551615");
  REQUIRE(ref);
  CHECK(ref->id == 42);
  CHECK(ref->generation == UINT64_MAX);
  for (auto value : {"42", "0@1", "1@0", "-1@2", "4294967296@1", "42@18446744073709551616", "42@1@2", "1@2x"})
    CHECK_FALSE(cli::window_ref(value));
}

TEST_CASE("screen assignment honors offset screens, slivers and fully offscreen windows") {
  auto state = example();
  state.screens[0].frame = {0, 0, 1728, 1117};
  state.screens[1].frame = {-1920, -500, 1920, 1080};
  auto& window = state.windows[0];
  window.frame = {-10, -400, 600, 300};
  auto view = run(state, R"({"ref":"10@17"})", false);
  REQUIRE(view);
  CHECK((*view)["screens"].get_array()[0]["primary"].get_boolean());
  CHECK_FALSE((*view)["screens"].get_array()[1]["primary"].get_boolean());
  auto wrong = cli::verify(*view, *cli::read_object(R"({"ref":"10@17","visible":true,"screen":2})"));
  REQUIRE(wrong);
  CHECK(cli::incomplete(*wrong));
  CHECK((*wrong)["actual"]["screen"].as<int>() == 1);
  CHECK((*wrong)["actual"]["visible"].get_boolean());
  window.frame.x = 0;
  view = run(state, R"({"ref":"10@17"})", false);
  REQUIRE(view);
  CHECK((*view)["windows"].get_array()[0]["screen"].as<int>() == 0);
  CHECK_FALSE((*view)["windows"].get_array()[0]["visible"].get_boolean());
}

TEST_CASE("coverage clips displays and overlapping managed windows and unmanaged panels exactly once") {
  auto s = example();
  s.windows[0].frame = {0, 30, 100, 100};
  s.windows[1].frame = {0, 30, 40, 100};
  auto reply = proto::parse_reply(proto::state_line("1", s));
  auto snapshot = cli::read_object(reply->result);
  REQUIRE(snapshot);
  platform::Layers layers{{99, 99, {25, 30, 25, 100}}, {20, 2, s.windows[1].frame}, {10, 1, s.windows[0].frame}};
  auto check = [&](std::string_view args) {
    auto params = cli::read_object(args);
    REQUIRE(params);
    auto view = cli::space(*snapshot, cli::Json::object_t{}, false);
    REQUIRE(view);
    cli::coverage(*view, *snapshot, *params, layers);
    auto result = cli::verify(*view, *params);
    REQUIRE(result);
    return *result;
  };
  auto uncovered = check(R"({"ref":"10@17","point":{"x":50,"y":30},"min_visible":50})");
  CHECK_FALSE(cli::incomplete(uncovered));
  auto& actual = uncovered["actual"];
  CHECK(actual["visible_percent"].as<double>() == 50);
  CHECK(actual["z_index"].as<int>() == 2);
  auto& panels = actual["covered_by"].get_array();
  REQUIRE(panels.size() == 2);
  CHECK_FALSE(panels[0].contains("ref"));
  CHECK(panels[1]["ref"].get_string() == "20@18446744073709551615");
  auto obscured = check(R"({"ref":"10@17","point":{"x":49,"y":80},"min_visible":51,"unobscured":true})");
  CHECK(obscured["mismatches"].get_array().size() == 3);
  auto edge = check(R"({"ref":"10@17","point":{"x":100,"y":30}})");
  CHECK(cli::incomplete(edge));
  auto view = cli::space(*snapshot, cli::Json::object_t{}, false);
  REQUIRE(view);
  auto with_wallpaper = layers;
  with_wallpaper.push_back({100, 100, {0, 0, 1920, 1080}, true});
  cli::coverage(*view, *snapshot, cli::Json::object_t{}, with_wallpaper);
  double free = 0;
  for (const auto& piece : (*view)["screens"].get_array()[0]["free_regions"].get_array())
    free += piece["w"].as<double>() * piece["h"].as<double>();
  CHECK(free == 1920 * 1050 - 100 * 100);
  layers.back().pid = 2;
  CHECK(cli::incomplete(check(R"({"ref":"10@17","min_visible":0})")));
  layers.back().pid = 1;
  layers.back().frame.x += 1;
  CHECK(cli::incomplete(check(R"({"ref":"10@17","point":{"x":60,"y":60}})")));
}

TEST_CASE("tile redistributes bounded columns, rows and master-stack regions or gives an actionable refusal") {
  auto s = example();
  s.windows[2].minimized = false;
  s.windows[0].min_w = 1100.2;
  auto plan = run(s, R"({"screen":2,"targets":["10@17","app=editor"]})");
  REQUIRE(plan);
  CHECK((*plan)["frames"].get_array()[0]["w"].as<int>() == 1101);
  CHECK((*plan)["frames"].get_array()[1]["w"].as<int>() == 819);
  s.windows[1].max_w = 500.8;
  plan = run(s, R"({"screen":2,"targets":["10@17","app=editor"]})");
  REQUIRE(plan);
  CHECK((*plan)["frames"].get_array()[0]["w"].as<int>() == 1420);
  s.windows[0].min_w = 0;
  s.windows[1].min_h = 350;
  plan = run(s, R"({"screen":2,"targets":["10@17","app=editor","30@22"],"region":"bottom","layout":"master-stack"})");
  REQUIRE(plan);
  auto& frames = (*plan)["frames"].get_array();
  CHECK(frames[0]["h"].as<int>() == 525);
  CHECK(frames[0]["y"].as<int>() == 555);
  CHECK(frames[1]["h"].as<int>() == 350);
  CHECK(frames[1]["w"].as<int>() == 500);
  CHECK(frames[2]["h"].as<int>() == 175);
  CHECK(frames[2]["y"].as<int>() == 905);
  CHECK(frames[1]["x"].as<int>() == frames[2]["x"].as<int>());
  s.windows[2].min_h = 180;
  auto too_small =
      run(s, R"({"screen":2,"targets":["10@17","app=editor","30@22"],"region":"bottom","layout":"master-stack"})");
  REQUIRE_FALSE(too_small);
  CHECK(too_small.error().code == "size_constraint");
  CHECK(too_small.error().message.contains("530"));
  CHECK(too_small.error().message.contains("525"));
}

TEST_CASE("odd negative-origin regions share an edge and feasible weighted splits stay inside all bounds") {
  auto state = example();
  auto left = run(state, R"({"screen":1,"targets":["10@17"],"region":"left"})");
  auto right = run(state, R"({"screen":1,"targets":["10@17"],"region":"right"})");
  REQUIRE(left);
  REQUIRE(right);
  auto& l = (*left)["frames"].get_array()[0];
  auto& r = (*right)["frames"].get_array()[0];
  CHECK(l["x"].as<int>() + l["w"].as<int>() == r["x"].as<int>());
  CHECK(r["x"].as<int>() + r["w"].as<int>() == 0);

  state.windows[2].minimized = false;
  for (int i = 1; i <= 128; ++i) {
    CAPTURE(i);
    // The 1689 available points always admit a 600 + 600 + 489 split.
    auto& windows = state.windows;
    windows[0].min_w = (i * 37) % 600 + 1;
    windows[1].min_w = (i * 113) % 600 + 1;
    windows[2].min_w = (i * 991) % 489 + 1;
    windows[0].max_w = 600 + (i * 631) % 500;
    windows[1].max_w = 600 + (i * 17) % 500;
    windows[2].max_w = 489 + (i * 131) % 500;
    auto plan = run(state, R"({"screen":1,"targets":["10@17","app=editor","30@22"],"gap":10,"weights":[1,100000,13]})");
    REQUIRE(plan);
    const auto& frames = (*plan)["frames"].get_array();
    int x = -1719;
    for (std::size_t j = 0; j < 3; ++j) {
      int w = frames[j]["w"].as<int>();
      CHECK(frames[j]["x"].as<int>() == x);
      CHECK(w >= windows[j].min_w);
      CHECK(w <= windows[j].max_w);
      x += w + 10;
    }
    CHECK(x == 0);
  }
}

TEST_CASE("placement restrictions never mask membership of an inactive Desktop") {
  auto state = example();
  auto& window = state.windows[0];
  window.space = 99;
  for (bool fullscreen : {true, false}) {
    window.fullscreen = fullscreen;
    window.standard = fullscreen;
    auto view = run(state, R"({"ref":"10@17"})", false);
    REQUIRE(view);
    const auto& row = (*view)["windows"].get_array().front();
    CHECK(row.contains("blocked"));
    CHECK_FALSE(row["visible"].get_boolean());
  }
}
