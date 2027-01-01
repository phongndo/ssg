#include "core/plan.hpp"

#include <doctest/doctest.h>

#include <algorithm>

#include "core/reduce.hpp"
#include "proto/proto.hpp"
#include "record/record.hpp"

using namespace ssg;
using namespace std::chrono_literals;

namespace {
State desktop() {
  State s;
  s.caps.accessibility = true;
  s.apps = {{1, {"app", ""}}};
  s.front = 1;
  s.windows = {{40, 1, "one", {0, 0, 300, 200}}, {41, 1, "two", {300, 0, 300, 200}}};
  for (auto& w : s.windows) {
    w.generation = ++s.next_generation;
    s.homes[w.id] = w.frame;
  }
  return s;
}

const ReplyTo client{42, "7"};

Response only_reply(const std::vector<Effect>& effects) {
  REQUIRE(effects.size() == 1);
  const auto& r = std::get<Reply>(effects.front());
  CHECK(r.to == client);
  return r.response;
}

Apply arrangement() {
  return Apply{{{40, 0, 0, 400, 300}, {41, 400, 0, 500, 300}}};
}
}  // namespace

TEST_CASE("plans reject an invalid row without effects, including when earlier rows could supersede work") {
  auto s = desktop();
  auto plan = arrangement();
  SUBCASE("missing") {
    plan.frames.back().id = 99;
  }
  SUBCASE("wrong generation") {
    plan.frames.back().generation = 99;
  }
  SUBCASE("duplicate") {
    plan.frames.back().id = 40;
  }
  SUBCASE("minimized") {
    s.windows.back().minimized = true;
  }
  SUBCASE("constraint") {
    s.windows.back().min_w = 501;
  }
  SUBCASE("wrong focus") {
    plan.focus = WindowFocus{99};
  }
  SUBCASE("stale revision") {
    plan.revision = layout_revision(s);
    s.windows.back().frame.x += 1;
  }
  SUBCASE("no actions") {
    plan.frames.clear();
  }
  SUBCASE("drag in progress") {
    s.pointer_down = true;
    s.dragged.insert(40);
  }
  SUBCASE("confirmed refusal") {
    s.frame_evidence[41] = {Rect{400, 0, 500, 300}, s.windows.back().frame, true, true, 500ms};
  }
  SUBCASE("unavailable") {
    s.apps.front().hidden = true;
  }
  auto result = only_reply(reduce_in_place(s, RequestReceived{client, plan, 1s}));
  CHECK(std::holds_alternative<Failure>(result));
  CHECK(s.framing.empty());
  CHECK(s.plans.empty());
  CHECK_FALSE(s.focusing);
}

TEST_CASE("layout revisions ignore focus order but track dimension scale, signs, and eligibility") {
  auto s = desktop();
  auto first = layout_revision(s);
  s.windows[0].frame.x = -0.0;
  CHECK(layout_revision(s) == first);
  std::ranges::reverse(s.windows);
  CHECK(layout_revision(s) == first);
  SUBCASE("exponents") {
    s.windows.back().frame = {1024, 512, 600, 400};
  }
  SUBCASE("negative origins") {
    s.windows.front().frame.x *= -1;
  }
  SUBCASE("last dimension") {
    s.windows.front().max_h = 512;
  }
  SUBCASE("subrole") {
    s.windows.back().subrole = "AXDialog";
  }
  CHECK(layout_revision(s) != first);
}

TEST_CASE("dry-run describes changes with lifetime guards and does not schedule work") {
  auto s = desktop();
  auto plan = arrangement();
  plan.revision = layout_revision(s);
  plan.dry_run = true;
  s.windows[0].title = "renamed";
  s.dragged.insert(40);  // after release the drag set lives until the next press
  s.focused[1] = 41;
  auto r = std::get<Applied>(only_reply(reduce_in_place(s, RequestReceived{client, plan, 1s})));
  REQUIRE(r.changes.size() == 2);
  CHECK(r.dry_run);
  CHECK(r.revision == plan.revision);
  CHECK(r.changes[0].generation == s.windows[0].generation);
  CHECK(s.framing.empty());
  CHECK(s.plans.empty());
  auto wire = proto::parse_reply(proto::reply_line("7", r));
  REQUIRE(wire);
  CHECK(wire->result.contains(R"("action":"resize")"));
}

TEST_CASE("a plan gives one ordered result after out-of-order readbacks and timeout") {
  auto s = desktop();
  auto plan = arrangement();
  auto effects = reduce_in_place(s, RequestReceived{client, plan, 1s});
  REQUIRE(s.framing.size() == 2);
  CHECK_FALSE(violation(s));
  auto broken = s;
  broken.framing.erase(41);
  CHECK(violation(broken));
  CHECK(s.plans.size() == 1);
  auto second = s.framing.at(41).seq;
  auto first = s.framing.at(40).seq;
  Window w = s.windows.back();
  w.frame = {400, 0, 499, 300};
  auto ack = WindowFramed{41, second, w, "", 2s};
  CHECK(reduce_in_place(s, ack).empty());
  CHECK(reduce_in_place(s, ack).empty());
  auto result = std::get<Applied>(only_reply(reduce_in_place(s, DeadlineFired{first, 5s})));
  REQUIRE(result.changes.size() == 2);
  CHECK_FALSE(result.complete);
  CHECK(result.changes[0].status == "timeout");
  CHECK(result.changes[1].actual == w.frame);
  CHECK(result.changes[1].status == "adjusted");
  CHECK(s.plans.empty());
  CHECK(reduce_in_place(s, DeadlineFired{second, 5s}).empty());
}

TEST_CASE("plan completion includes exact focus and already positioned frames") {
  auto s = desktop();
  Apply plan{{{40, 0, 0, 300, 200}}, WindowFocus{41}};
  auto effects = reduce_in_place(s, RequestReceived{client, plan, 1s});
  REQUIRE(s.focusing);
  auto raised = WindowRaised{41, s.focusing->seq, "", 2s};
  effects = reduce_in_place(s, raised);
  REQUIRE(s.focusing);
  CHECK(s.plans.size() == 1);
  auto result = std::get<Applied>(only_reply(reduce_in_place(s, WindowFocused{1, 41, 2100ms, s.focusing->seq})));
  CHECK(result.complete);
  CHECK(result.changes[0].action == "unchanged");
  CHECK(result.changes[1].status == "focused");
  CHECK(s.plans.empty());
}

TEST_CASE("new commands round-trip through protocol and event recording") {
  for (auto method : proto::methods()) {
    auto parsed = proto::parse_params(method.name, method.example);
    REQUIRE(parsed);
    if (auto* plan = std::get_if<Apply>(&*parsed)) {
      plan->frames.front().generation = 84;
      plan->focus = WindowFocus{42, 84};
      plan->revision = 123;
    }
    auto json = record::line(RequestReceived{client, *parsed, 1s});
    auto event = record::parse(json);
    REQUIRE_MESSAGE(event, json);
    CHECK(record::line(*event) == json);
  }
  CHECK_FALSE(proto::parse_params("apply", R"({"frames":[]})"));
  CHECK_FALSE(proto::parse_params("apply", R"({"frames":[{"id":1,"h":20,"w":30,"bogus":0}]})"));
  CHECK_FALSE(proto::parse_params("subscribe", R"({"channel":"bogus"})"));
}

TEST_CASE("superseded plan rows resolve only their own client, even for a shared frame target") {
  auto s = desktop();
  auto plan = arrangement();
  plan.focus = WindowFocus{41};
  (void)reduce_in_place(s, RequestReceived{client, plan, 1s});
  auto stale_raise = s.focusing->seq;
  auto seq = s.framing.at(41).seq;
  auto first = s.framing.at(40).seq;
  plan.frames.front().w = 450;
  const ReplyTo other{9, "8"};
  auto effects = reduce_in_place(s, RequestReceived{other, plan, 1100ms});
  CHECK_FALSE(violation(s));
  CHECK(s.framing.at(41).seq == seq);
  CHECK(s.framing.at(40).seq != first);
  REQUIRE(s.plans.size() == 1);
  int replies = 0;
  for (const auto& effect : effects) {
    auto* r = std::get_if<Reply>(&effect);
    if (!r) continue;
    ++replies;
    CHECK(r->to == client);
    auto& result = std::get<Applied>(r->response);
    CHECK_FALSE(result.complete);
    for (const auto& row : result.changes) CHECK(row.status == "superseded");
  }
  CHECK(replies == 1);
  CHECK(reduce_in_place(s, WindowRaised{41, stale_raise, "", 1200ms}).empty());
  CHECK(reduce_in_place(s, DeadlineFired{first, 4s}).empty());
  auto closed = reduce_in_place(s, WindowsListed{1, {}, std::nullopt, 4100ms});
  REQUIRE(closed.size() == 1);
  auto& second = std::get<Reply>(closed.front());
  CHECK(second.to == other);
  auto& result = std::get<Applied>(second.response);
  for (const auto& row : result.changes) CHECK(row.status == "window_closed");
  CHECK(s.plans.empty());
  CHECK_FALSE(violation(s));
}

TEST_CASE("a full plan survives a mid-plan reorder and out-of-order readbacks on a large desktop") {
  State s;
  s.caps.accessibility = true;
  s.screens = {{1, "Main", {0, 0, 1728, 1117}, {0, 33, 1728, 1084}, 5}};
  constexpr int kApps = 130;
  constexpr int kPerApp = 5;  // 650 visible windows (>512)
  for (int i = 0; i < kApps; ++i) {
    const Pid pid = 100 + i;
    s.apps.push_back({pid, {"app." + std::to_string(i), ""}});
    for (int j = 0; j < kPerApp; ++j) {
      const auto id = static_cast<WindowId>(1000 + i * 16 + j);
      s.windows.push_back({id, pid, "w", {10, 50, 400, 300}, true, false, false, 5, s.next_generation++});
      s.homes[id] = s.windows.back().frame;
      s.focused[pid] = id;
    }
    if (i < 20) {
      const auto away_id = static_cast<WindowId>(1000 + i * 16 + kPerApp);
      Window away{away_id, pid, "away", {0, 0, 200, 200}, true, false, false, 6, s.next_generation++};
      s.elsewhere[away_id] = away;
      s.homes[away_id] = away.frame;
    }
  }
  s.front = s.apps.front().pid;

  InvariantChecker checker;
  REQUIRE_FALSE(checker.check(s));

  Apply plan;
  for (std::size_t i = 0; i < kMaxPlanFrames; ++i) {
    const auto& w = s.windows[(i * 2) % s.windows.size()];
    plan.frames.push_back({w.id, 20 + static_cast<double>(i), 60, 450, 320, w.generation});
  }
  const auto focus_target = s.windows.front();
  plan.focus = WindowFocus{focus_target.id, focus_target.generation};
  plan.revision = layout_revision(s);

  // Reject duplicate windows and stale lifetimes before issuing any work.
  {
    auto dup = plan;
    dup.frames.back() = dup.frames.front();
    CHECK(std::holds_alternative<Failure>(only_reply(reduce_in_place(s, RequestReceived{client, dup, 1s}))));
    auto stale = plan;
    stale.frames[100].generation += 999;
    CHECK(std::holds_alternative<Failure>(only_reply(reduce_in_place(s, RequestReceived{client, stale, 1s}))));
  }

  REQUIRE_FALSE(reduce_in_place(s, RequestReceived{client, plan, 1s}).empty());
  REQUIRE(s.framing.size() == kMaxPlanFrames);
  REQUIRE(s.focusing);
  REQUIRE_FALSE(checker.check(s));

  auto reject = [&](auto corrupt) {
    auto broken = s;
    corrupt(broken);
    auto error = plan_violation(broken);
    REQUIRE(error);
    CHECK(checker.check(broken) == error);
  };
  reject([&](State& bad) { bad.framing.erase(plan.frames[17].id); });
  reject([](State& bad) { --bad.plans.begin()->second.remaining; });
  reject([](State& bad) { bad.plans.begin()->second.result.changes[10].status = "settled"; });
  reject([&](State& bad) { bad.framing.at(plan.frames[5].id).reply->row = 4; });
  reject([&](State& bad) { bad.framing.at(plan.frames[5].id).reply->row = kMaxPlanFrames + 1; });
  reject([](State& bad) { bad.focusing.reset(); });

  // Reorder an app's windows mid-plan so cached window_hints become stale.
  std::vector<Window> reordered;
  for (const auto& w : s.windows) {
    if (w.pid == s.apps[0].pid) reordered.push_back(w);
  }
  std::ranges::reverse(reordered);
  (void)reduce_in_place(s, WindowsListed{s.apps[0].pid, reordered, reordered.front().id, 1100ms});
  CHECK_FALSE(checker.check(s));

  // Settle all 256 frames out of order and verify invariants on every readback.
  for (std::size_t i = 0; i < kMaxPlanFrames; ++i) {
    const WindowId wid = plan.frames[(i * 97 + 13) % kMaxPlanFrames].id;
    const auto op = s.framing.at(wid);
    auto win_it = std::ranges::find(s.windows, wid, &Window::id);
    REQUIRE(win_it != s.windows.end());
    Window observed = *win_it;
    observed.frame = op.target;
    CHECK(reduce_in_place(s, WindowFramed{wid, op.seq, observed, "", 2s}).empty());
    CHECK(win_it->frame == observed.frame);
    CHECK_FALSE(checker.check(s));
  }
  (void)reduce_in_place(s, WindowRaised{focus_target.id, s.focusing->seq, "", 2100ms});
  CHECK_FALSE(checker.check(s));
  auto settled = only_reply(reduce_in_place(
      s, WindowFocused{focus_target.pid, focus_target.id, 2200ms, s.focusing->seq, focus_target.generation}));
  auto& applied = std::get<Applied>(settled);
  CHECK(applied.complete);
  REQUIRE(applied.changes.size() == kMaxPlanFrames + 1);
  for (std::size_t i = 0; i < kMaxPlanFrames; ++i) {
    CHECK(applied.changes[i].id == plan.frames[i].id);
    CHECK(applied.changes[i].status == "settled");
  }
  CHECK(applied.changes.back().status == "focused");
  CHECK(s.plans.empty());
  CHECK(s.framing.empty());
  CHECK_FALSE(checker.check(s));
}

TEST_CASE("plan_violation checks multiple concurrent plans across fast and fallback paths") {
  State s;
  s.apps = {{1, {"app", ""}}};
  s.front = 1;
  for (WindowId id = 10; id < 22; ++id) {
    s.windows.push_back({id, 1, "w", {0, 0, 200, 200}, true, false, false, 0, s.next_generation++});
    s.homes[id] = s.windows.back().frame;
  }
  InvariantChecker checker;
  for (std::uint64_t i = 0; i < 10; ++i) {
    const WindowId id = static_cast<WindowId>(10 + i);
    const ReplyTo c{i + 1, std::to_string(i + 1)};
    (void)reduce_in_place(s, RequestReceived{c, Apply{{{id, 10, 10, 300, 300}}}, 1s});
    CHECK_FALSE(plan_violation(s));
    CHECK_FALSE(checker.check(s));
    if (i == 1 || i == 9) {  // Exercise both a row scan and a direct lookup.
      auto broken = s;
      broken.framing.erase(id);
      CHECK(plan_violation(broken));
      CHECK(checker.check(broken) == plan_violation(broken));
    }
  }
  CHECK(s.plans.size() == 10);
}

TEST_CASE("restore checks focus at dispatch even when the layout revision remains valid") {
  auto s = desktop();
  s.focused[1] = 40;
  auto plan = arrangement();
  plan.revision = layout_revision(s);
  plan.focus = {41, s.windows[1].generation};
  plan.expected_focus = {40, s.windows[0].generation};
  auto accepted = prepare_plan(s, plan, {});
  REQUIRE(accepted);
  REQUIRE(accepted->previous_focus);
  CHECK(accepted->previous_focus->id == 40);
  s.focusing = PendingFocus{};
  auto busy = prepare_plan(s, plan, {});
  REQUIRE_FALSE(busy);
  CHECK(busy.error().code == "busy");
  s.focusing.reset();
  s.summon = PendingSummon{};
  busy = prepare_plan(s, plan, {});
  REQUIRE_FALSE(busy);
  CHECK(busy.error().code == "busy");
  s.summon.reset();
  s.focused[1] = 41;
  CHECK(layout_revision(s) == plan.revision);
  const auto effects = reduce_in_place(s, RequestReceived{client, plan, {}});
  CHECK(std::get<Failure>(only_reply(effects)).code == "stale_focus");
  CHECK(s.plans.empty());
  CHECK(s.framing.empty());
}
