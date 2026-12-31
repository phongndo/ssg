// A repeatable, in-process benchmark. No sockets, Accessibility calls or
// changes to the user's desktop. Every event has the daemon's invariant check.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <print>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config/config.hpp"
#include "core/plan.hpp"
#include "core/reduce.hpp"
#include "daemon/lua_snapshots.hpp"
#include "proto/proto.hpp"
#include "record/record.hpp"

namespace {
using namespace ssg;

std::vector<Effect> dispatch(State& s, const Event& event) {
  auto effects = reduce_in_place(s, event);
  static InvariantChecker invariants;
  if (auto broken = invariants.check(s)) throw std::runtime_error(*broken);
  return effects;
}

State desktop(int apps, int per_app) {
  State s;
  s.caps.accessibility = true;
  s.screens = {{1, "Built-in", {0, 0, 1728, 1117}, {0, 33, 1728, 1084}, 5}};
  for (int i = 0; i < apps; ++i) {
    Pid pid = 314 + 113 * i;
    s.apps.push_back({pid, {std::format("org.example.app{}", i), std::format("/Applications/Example {}.app", i)}});
    for (int j = 0; j < per_app; ++j) {
      auto id = static_cast<WindowId>(1010 + i + 101 * j);
      auto title = j % 2 ? std::format("Design notes — workspace {} / window {}", i, j) : "Terminal";
      s.windows.push_back({id, pid, title, {10, 50, 900, 700}, true, false, false, 5});
      s.windows.back().generation = s.next_generation++;
      s.homes[id] = s.windows.back().frame;
      s.focused[pid] = id;
    }
  }
  s.front = s.apps.front().pid;
  s.bindings.push_back({{12, kAlt}, FocusPrevious{}, "init.lua:30"});
  s.hooks.push_back({std::string(kWindowChanged), {1, 2}, "init.lua:41"});
  s.config = {"/home/example/.config/ssg/init.lua", true, "", s.bindings.size()};
  for (int i = 0; i < 4; ++i)
    dispatch(s, ScriptCommand{StoreSet{std::format("layout{}", i), std::string(2048, 's')}, {}});
  return s;
}

std::vector<Event> activity(const State& s) {
  std::vector<Event> events;
  for (std::size_t i = 0; i < 32; ++i) {
    Window w = s.windows[(i * 17 + 1) % s.windows.size()];
    Time t{1000000000 * (i + 1)};
    events.emplace_back(KeyDown{{12, kAlt}, false, t});
    events.emplace_back(AppActivated{s.apps[1 - i % 2].pid, t + Time{1000}});
    events.emplace_back(WindowFocused{w.pid, w.id, t + Time{2000}});
    events.emplace_back(PointerChanged{true, false, t + Time{3000}});
    for (int x : {40, 80, 120}) {
      w.frame.x = x;
      events.emplace_back(WindowUpdated{w, t + Time{3000 + x * 1000}});
    }
    events.emplace_back(PointerChanged{false, true, t + Time{150000}});
    events.emplace_back(DeadlineFired{2 * i + 1, t + Time{150000000}});
    events.emplace_back(ScriptCommand{WindowFrame{w.id, 10, 50, 900, 700}, t + Time{160000000}});
    w.frame.x = 10;
    events.emplace_back(WindowFramed{w.id, 2 * i + 2, w, "", t + Time{170000000}});
    events.emplace_back(DeadlineFired{2 * i + 2, t + Time{180000000}});
  }
  return events;
}

std::vector<Event> listings(const State& s) {
  std::vector<Event> events;
  for (const auto& app : s.apps) {
    WindowsListed list{app.pid, {}, s.focused.at(app.pid), {}};
    for (const auto& w : s.windows)
      if (w.pid == app.pid) list.windows.push_back(w);
    events.emplace_back(list);
    std::ranges::reverse(list.windows);
    events.emplace_back(list);
    events.emplace_back(list);
    list.elsewhere.push_back(list.windows.back().id);
    list.windows.pop_back();
    events.emplace_back(list);
    events.push_back(events[events.size() - 4]);
  }
  return events;
}

// Repeat whole sequences. Reset the deadline counter between completed
// traces so the recorded frame acknowledgements keep matching.
template <class Sequence, class Decode>
std::size_t play(State& s, const Sequence& events, Decode decode) {
  s.next_deadline = 1;
  std::size_t count = 0;
  for (const auto& event : events) count += dispatch(s, decode(event)).size();
  if (s.summon || !s.framing.empty()) throw std::runtime_error("unfinished trace");
  return count;
}

// Listings emit no effects and restore the initial desktop. Check the
// intermediate states once, on a copy, before timing the same trace.
std::size_t verify_listings(const State& initial, const std::vector<Event>& events) {
  if (events.size() != initial.apps.size() * 5) throw std::runtime_error("unexpected listing count");
  State s = initial;
  std::size_t checked = 0;
  for (const auto& app : initial.apps) {
    auto owned = std::views::filter([pid = app.pid](const Window& w) { return w.pid == pid; });
    auto original = initial.windows | owned;
    auto check = [&](auto&& expected, std::optional<WindowId> away = {}) {
      const auto& event = events.at(checked++);
      const auto* list = std::get_if<WindowsListed>(&event);
      if (!list || list->pid != app.pid) throw std::runtime_error(std::format("unexpected listing {}", checked));
      if (play(s, std::span(&event, 1), std::identity{}) != 0)
        throw std::runtime_error(std::format("unexpected effects after listing {}", checked));
      if (!std::ranges::equal(s.windows | owned, expected))
        throw std::runtime_error(std::format("wrong window order after listing {}", checked));
      if (s.elsewhere.size() != (away ? 1u : 0u) || (away && !s.elsewhere.contains(*away)))
        throw std::runtime_error(std::format("wrong off-screen windows after listing {}", checked));
    };
    check(original);
    check(original | std::views::reverse);
    check(original | std::views::reverse);
    check(original | std::views::drop(1) | std::views::reverse, original.front().id);
    check(original);
  }
  return checked;
}

struct Keys {
  config::Runtime lua;
  State s;
  LuaSnapshots snapshots;

  explicit Keys(State state, const std::string& path = SSG_EXAMPLE_CONFIG) : s(std::move(state)) {
    config::World world;
    world.read(s);
    auto config = lua.load(path, world).value();
    dispatch(s, ConfigLoaded{std::move(config.bindings), std::move(config.hooks), {}});
  }

  std::uint64_t batch_id = 0;

  // One listing, one snapshot, N ordered calls, as in the daemon. Count
  // writes so the benchmark also detects accidental quadratic fan-out.
  std::size_t listing(const Event& event, std::size_t expected_frames) {
    auto effects = dispatch(s, event);
    auto count = config::batch_size(effects);
    if (count != 32) throw std::runtime_error("expected 32 window hooks");
    auto snapshot = snapshots.capture([&](config::World& w) { w.read(s); });
    config::Batch batch{++batch_id, 0, count};
    std::size_t frames = 0, saves = 0;
    for (auto& effect : effects) {
      auto* hook = std::get_if<CallLua>(&effect);
      if (!hook) continue;
      ++batch.index;
      auto commands =
          lua.call(hook->function, *snapshot, std::chrono::milliseconds(200), hook->window, hook->gone, batch).value();
      for (const auto& cmd : commands) {
        if (std::holds_alternative<WindowFrame>(cmd)) ++frames;
        if (std::holds_alternative<StoreSet>(cmd)) ++saves;
      }
    }
    if (frames != expected_frames || saves != 1)
      throw std::runtime_error(std::format("burst emitted {} frames and {} saves", frames, saves));
    return frames + saves;
  }

  std::size_t key(Chord chord) {
    auto effects = dispatch(s, KeyDown{chord, false, {}});
    auto snapshot = snapshots.capture([&](config::World& w) { w.read(s); });
    auto commands = lua.call(std::get<CallLua>(effects.at(0)).function, *snapshot).value();
    // Simulate successful frame and focus changes for the next key.
    for (const auto& cmd : commands) {
      if (auto* frame = std::get_if<WindowFrame>(&cmd)) {
        auto w = std::ranges::find(s.windows, frame->id, &Window::id);
        if (w == s.windows.end()) throw std::runtime_error("frame for missing window");
        s.homes[w->id] = w->frame = {frame->x, frame->y, frame->w, frame->h};
      } else if (auto* focus = std::get_if<WindowFocus>(&cmd)) {
        auto w = std::ranges::find(s.windows, focus->id, &Window::id);
        if (w == s.windows.end()) throw std::runtime_error("focus for missing window");
        dispatch(s, WindowFocused{w->pid, w->id, {}});
        dispatch(s, AppActivated{w->pid, {}});
      } else {
        dispatch(s, ScriptCommand{cmd, {}});
      }
    }
    return commands.size();
  }
};

template <class Run>
void measure(std::string_view name, int repeats, std::size_t batch, Run run, std::size_t count = 0) {
  using Clock = std::chrono::steady_clock;
  std::array<double, 9> times{};
  for (int i = 0; i < repeats / 5 + 1; ++i) count += run();
  for (double& sample : times) {
    auto start = Clock::now();
    for (int i = 0; i < repeats; ++i) count += run();
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    sample = ns / static_cast<double>(batch * repeats);
  }
  std::ranges::sort(times);
  std::println("{}\t{:.2f}\t{}", name, times[times.size() / 2], count);
}

void arrangement(std::string_view name, State arranged, int repeats) {
  // A guarded arrangement up to the frame limit, with out-of-order
  // readbacks and an exact focus confirmation. No real AX latency here.
  Apply plan;
  auto windows = arranged.windows | std::views::take(kMaxPlanFrames);
  for (const auto& w : windows) plan.frames.push_back({w.id, 10, 50, 900, 700, w.generation});
  bool left = false;
  measure(name, repeats, 1, [&] {
    left = !left;
    for (auto& frame : plan.frames) frame.x = left ? 0 : 10;
    const auto& target = arranged.windows[left ? 0 : 1];
    plan.focus = WindowFocus{target.id, target.generation};
    plan.revision = layout_revision(arranged);
    auto effects = dispatch(arranged, RequestReceived{{1, "1"}, plan, {}});
    if (arranged.framing.size() != plan.frames.size() || !arranged.focusing)
      throw std::runtime_error("incomplete plan dispatch");
    for (auto& win : std::views::reverse(windows)) {
      auto op = arranged.framing.at(win.id);
      auto observed = win;
      observed.frame = op.target;
      dispatch(arranged, WindowFramed{win.id, op.seq, observed, "", {}});
    }
    dispatch(arranged, WindowRaised{target.id, arranged.focusing->seq, "", {}});
    auto settled =
        dispatch(arranged, WindowFocused{target.pid, target.id, {}, arranged.focusing->seq, target.generation});
    if (settled.size() != 1 || !arranged.plans.empty() ||
        !std::get<Applied>(std::get<Reply>(settled.front()).response).complete)
      throw std::runtime_error("incomplete plan settlement");
    return effects.size();
  });
}

long history_heap(int depth) {
  auto s = desktop(8, 16);
  dispatch(s, ScriptCommand{StoreSet{"depth", std::to_string(depth)}, {}});
  const auto fixture = std::filesystem::path(SSG_EXAMPLE_CONFIG).parent_path().parent_path() / "bench" / "history.lua";
  Keys k(std::move(s), fixture.string());
  k.key(parse_chord("alt-1").value());
  const auto grow = parse_chord("alt-2").value(), shrink = parse_chord("alt-3").value();
  for (int i = 0; i < 32; ++i) {
    if (k.key(i % 2 ? shrink : grow) < 2) throw std::runtime_error("history fixture did not change a split");
  }
  k.key(parse_chord("alt-4").value());
  return std::stol(k.s.store.at("heap"));
}

void scale() {
  arrangement("arrange256", desktop(16, 16), 6);
  auto large = desktop(64, 16);
  auto events = activity(large);
  measure("events1024", 3, events.size(), [&] { return play(large, events, std::identity{}); });
  arrangement("arrange1024", desktop(64, 16), 2);
  const auto idle = history_heap(0), full = history_heap(32);
  std::println("lua_bytes\t{}\t{}", full, full - idle);

  // Simulate a stalled Lua queue. Count distinct live backing bytes, not
  // allocator or process overhead. Every callback sees the full payload.
  State s = desktop(4, 4);
  std::array<std::string, 4> keys;
  for (std::size_t i = 0; i < keys.size(); ++i) {
    keys[i] = std::format("layout{}", i);
    dispatch(s, ScriptCommand{StoreSet{keys[i], std::string(65536, static_cast<char>('a' + i))}, {}});
  }
  LuaSnapshots snapshots;
  auto batch = [&] {
    std::array<std::shared_ptr<const config::World>, LuaSnapshots::capacity> jobs;
    for (auto& job : jobs) {
      job = snapshots.capture([&](config::World& w) { w.read(s); });
      if (!job || job->store.at("layout3").back() != 'd') throw std::runtime_error("snapshot mismatch");
    }
    return jobs;
  };
  {
    std::set<const char*> buffers;
    const auto jobs = batch();
    for (const auto& key : keys) {
      buffers.insert(s.store.at(key).data());
      for (const auto& job : jobs) buffers.insert(job->store.at(key).data());
    }
    std::println("store_bytes\t{}\t{}", buffers.size() * 65536, jobs.size());
  }
  measure("snapshot16", 25, 1, [&] { return batch().size(); });
}
}  // namespace

int main(int argc, char** argv) try {
  using namespace ssg;
  if (argc == 2 && std::string_view(argv[1]) == "--scale") {
    scale();
    return 0;
  }
  if (argc != 1) throw std::runtime_error("usage: ssg_benchmark [--scale]");
  State normal = desktop(12, 3), large = desktop(80, 5), listing = desktop(20, 5);
  auto events = activity(normal), busy = activity(large), lists = listings(listing);
  auto checked = verify_listings(listing, lists);
  measure("events", 100, events.size(), [&] { return play(normal, events, std::identity{}); });
  measure("large", 8, busy.size(), [&] { return play(large, busy, std::identity{}); });
  measure("listings", 125, lists.size(), [&] { return play(listing, lists, std::identity{}); }, checked);

  Keys marks(desktop(16, 4));
  Event query = RequestReceived{{1, "1"}, QueryState{}, {}};
  measure("state", 1000, 1, [&] {
    auto effects = dispatch(marks.s, query);
    const auto& reply = std::get<ReplyState>(effects.at(0));
    return proto::state_line(reply.to.id, marks.s).size();
  });

  State rpc = desktop(12, 3);
  std::vector<std::string> requests;
  for (const Command& cmd :
       std::vector<Command>{Ping{}, Summon{"org.example.app0", ""}, WindowFrame{1010, 10, 50, 900, 700},
                            WaitFront{"org.example.app0"}, StoreSet{"mark", "app"}}) {
    requests.push_back(proto::request_line(requests.size() + 1, method_name(cmd), proto::params_json(cmd)));
  }
  measure("rpc", 4000, requests.size(), [&] {
    std::size_t bytes = 0;
    for (const auto& line : requests) {
      auto r = proto::parse_request(line).value();
      auto effects = dispatch(rpc, RequestReceived{{1, r.id}, r.command, {}});
      auto& reply = std::get<Reply>(effects.at(0));
      auto result = proto::parse_reply(proto::reply_line(reply.to.id, reply.response)).value();
      if (!result.ok) throw std::runtime_error(result.message);
      bytes += result.result.size();
    }
    return bytes;
  });

  auto mark = parse_chord("alt-shift-m").value(), jump = parse_chord("alt-quote").value();
  measure("lua", 1500, 2, [&] {
    auto n = marks.key(mark);
    return n + marks.key(jump);
  });

  Keys tiles(desktop(6, 2));
  tiles.key(parse_chord("alt-slash").value());
  std::vector<Chord> actions;
  for (auto key : {"alt-tab", "alt-shift-equal", "alt-shift-h", "alt-shift-b", "alt-l", "alt-shift-f", "alt-shift-f"})
    actions.push_back(parse_chord(key).value());
  measure("tile", 150, actions.size(), [&] {
    std::size_t n = 0;
    for (auto key : actions) n += tiles.key(key);
    return n;
  });

  arrangement("arrange", desktop(4, 8), 100);

  Keys burst(desktop(1, 0));
  burst.key(parse_chord("alt-slash").value());
  Event open = WindowsListed{314, desktop(1, 32).windows, std::nullopt, {}};
  Event close = WindowsListed{314, {}, std::nullopt, {}};
  measure("burst", 30, 1, [&] {
    auto n = burst.listing(open, 32);
    return n + burst.listing(close, 0);
  });

  std::vector<std::string> lines;
  lines.reserve(events.size());
  for (const auto& event : events) lines.push_back(record::line(event));
  State replay = desktop(12, 3);
  measure("replay", 85, lines.size(),
          [&] { return play(replay, lines, [](const auto& line) { return record::parse(line).value(); }); });
} catch (const std::exception& error) {
  std::println(stderr, "ssg_benchmark: {}", error.what());
  return 1;
}
