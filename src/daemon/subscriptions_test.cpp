#include "daemon/subscriptions.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <future>
#include <glaze/glaze.hpp>
#include <thread>

#include "core/plan.hpp"

using namespace ssg;
using namespace std::chrono_literals;

namespace {

glz::generic read_event(ipc::Client& client) {
  auto raw = client.receive(1s);
  REQUIRE_MESSAGE(raw, raw.error());
  glz::generic decoded;
  REQUIRE_FALSE(glz::read_json(decoded, *raw));
  return decoded;
}

}  // namespace

TEST_CASE("subscriptions register the first snapshot before deltas and maintain per-channel sequences") {
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-stream-{}.sock", getpid())).string();
  std::promise<std::uint64_t> first, second;
  auto server = ipc::Server::start(path, [&](std::uint64_t id, const proto::Request& request) {
    (request.id == "1" ? first : second).set_value(id);
  });
  REQUIRE(server);
  auto all = ipc::Client::connect(path);
  auto focus = ipc::Client::connect(path);
  REQUIRE(all);
  REQUIRE(focus);
  REQUIRE(all->send(proto::request_line(1, "subscribe", R"({"channel":"all"})")));
  REQUIRE(focus->send(proto::request_line(2, "subscribe", R"({"channel":"focus"})")));
  auto a = first.get_future();
  auto b = second.get_future();
  REQUIRE(a.wait_for(1s) == std::future_status::ready);
  REQUIRE(b.wait_for(1s) == std::future_status::ready);
  auto aid = a.get();
  auto bid = b.get();

  State state;
  state.apps.push_back({17, {"com.example.app", ""}});
  state.front = 17;
  state.screens.push_back({1, "Display", {0, 0, 1200, 800}, {0, 20, 1200, 780}, 1, "uuid"});
  state.windows.push_back({1, 17, "A", {10, 20, 400, 500}});
  state.focused[17] = 1;
  state.windows.front().generation = 100;
  state.homes[1] = state.windows.front().frame;
  Subscriptions stream;
  stream.start(**server, aid, "1", "all", state);
  stream.start(**server, bid, "2", "focus", state);
  // Publish before reading either handshake.
  auto revision = layout_revision(state);
  state.windows[0].title = "changed\n\"";
  stream.publish(**server, state, WindowUpdated{});
  stream.publish(**server, state, WindowUpdated{});
  auto snapshot = read_event(*all);
  CHECK(snapshot["result"]["type"].get_string() == "snapshot");
  CHECK(snapshot["result"]["seq"].get_number() == 0);
  CHECK(snapshot["result"]["revision"].get_number() == static_cast<double>(revision));
  auto& rows = snapshot["result"]["windows"].get_array();
  REQUIRE(rows.size() == 1);
  CHECK(rows[0]["title"].get_string() == "A");
  CHECK(rows[0]["app"].get_string() == "com.example.app");
  CHECK(rows[0]["generation"].get_number() == 100);
  CHECK(snapshot["result"]["screens"][0]["uuid"].get_string() == "uuid");
  CHECK(snapshot["result"]["apps"][0]["app"]["bundle_id"].get_string() == "com.example.app");
  auto focus_only = read_event(*focus);
  CHECK_FALSE(focus_only["result"].contains("windows"));
  CHECK(focus_only["result"]["focus"]["id"].get_number() == 1);
  auto delta = read_event(*all);
  CHECK(delta["method"].get_string() == "event");
  CHECK(delta["params"]["seq"].get_number() == 1);
  auto& window_delta = delta["params"]["windows"];
  CHECK_FALSE(window_delta.contains("order"));
  CHECK(window_delta["upsert"][0]["title"].get_string() == state.windows[0].title);
  CHECK_FALSE(delta["params"].contains("focus"));
  CHECK_FALSE(delta["params"].contains("screens"));
  CHECK_FALSE(delta["params"].contains("apps"));

  state.windows.push_back({2, 17, "B", {5, 10, 500, 450}});
  state.focused[17] = 2;
  // One-shot reads neither register a new listener nor consume another
  // listener's baseline or sequence, even on an already subscribed socket.
  stream.start(**server, bid, "9", "all", state, true);
  auto snapshot_only = read_event(*focus);
  CHECK(snapshot_only["result"]["seq"].get_number() == 0);
  CHECK(snapshot_only["result"]["windows"].get_array().size() == 2);
  CHECK(snapshot_only["result"]["focus"]["id"].get_number() == 2);
  stream.publish(**server, state, WindowsListed{});
  auto update = read_event(*all);
  CHECK(update["params"]["seq"].get_number() == 2);
  CHECK(update["params"]["windows"]["upsert"].get_array().size() == 2);
  CHECK(update["params"]["windows"]["order"][1].get_number() == 2);
  auto selected = read_event(*focus);
  CHECK(selected["params"]["focus"]["id"].get_number() == 2);
  CHECK(selected["params"]["seq"].get_number() == 1);
  CHECK_FALSE(selected["params"].contains("windows"));

  std::ranges::reverse(state.windows);
  stream.publish(**server, state, WindowsListed{});
  auto reordered = read_event(*all);
  CHECK(reordered["params"]["windows"]["upsert"].get_array().empty());
  CHECK(reordered["params"]["windows"]["order"][0].get_number() == 2);
  state.windows.pop_back();
  state.apps[0].hidden = true;
  stream.publish(**server, state, AppHidden{});
  auto removed = read_event(*all);
  CHECK(removed["params"]["windows"]["removed"][0].get_number() == 1);
  CHECK(removed["params"]["windows"]["upsert"][0]["hidden"].get_boolean());
  CHECK(removed["params"]["apps"][0]["hidden"].get_boolean());

  state.homes[2] = state.windows[0].frame;
  stream.publish(**server, state, ScriptCommand{WindowFrame{2}});
  auto home = read_event(*all);
  CHECK(home["params"]["windows"]["upsert"][0]["home"]["w"].get_number() == 500);
  state.windows[0].title = "invalid \xff";
  stream.publish(**server, state, WindowUpdated{});
  auto title = read_event(*all);
  CHECK(title["params"]["windows"]["upsert"][0]["title"].get_string() == "invalid \uFFFD");

  // A revocation clears the AX inventory even if no app quit.
  state.windows.clear();
  state.focused.clear();
  state.caps.accessibility = false;
  stream.publish(**server, state, CapabilitiesChanged{state.caps, {}});
  auto revoked = read_event(*all);
  CHECK(revoked["params"]["windows"]["removed"][0].get_number() == 2);

  stream.start(**server, aid, "3", "screens", state);
  auto replaced = read_event(*all);
  CHECK(replaced["result"]["seq"].get_number() == 0);
  CHECK_FALSE(replaced["result"].contains("focus"));
  state.windows.clear();
  state.focused.clear();
  state.screens.clear();
  stream.publish(**server, state, ScreensChanged{});
  auto screens = read_event(*all);
  CHECK(screens["params"]["screens"].get_array().empty());
  CHECK_FALSE(screens["params"].contains("windows"));
  auto connection = (*server)->lifetime(aid);
  REQUIRE_FALSE(connection.expired());
  all = std::unexpected(std::string("closed"));
  auto until = std::chrono::steady_clock::now() + 1s;
  while (!connection.expired() && std::chrono::steady_clock::now() < until) std::this_thread::yield();
  CHECK(connection.expired());
  stream.publish(**server, state, WindowsListed{});
}

TEST_CASE("subscriptions release a blocked client while other channels keep flowing") {
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-stalled-{}.sock", getpid())).string();
  std::promise<std::uint64_t> first, second;
  auto server = ipc::Server::start(path, [&](std::uint64_t id, const proto::Request& request) {
    (request.id == "1" ? first : second).set_value(id);
  });
  REQUIRE(server);
  auto blocked = ipc::Client::connect(path);
  auto live = ipc::Client::connect(path);
  REQUIRE(blocked);
  REQUIRE(live);
  REQUIRE(blocked->send(proto::request_line(1, "subscribe", R"({"channel":"windows"})")));
  REQUIRE(live->send(proto::request_line(2, "subscribe", R"({"channel":"focus"})")));
  auto a = first.get_future();
  auto b = second.get_future();
  REQUIRE(a.wait_for(1s) == std::future_status::ready);
  REQUIRE(b.wait_for(1s) == std::future_status::ready);
  const auto id = a.get();
  State state;
  Subscriptions stream;
  stream.start(**server, id, "1", "windows", state);
  stream.start(**server, b.get(), "2", "focus", state);
  auto connection = (*server)->lifetime(id);
  REQUIRE_FALSE(connection.expired());
  for (int i = 0; i < 8 && !connection.expired(); ++i) (*server)->send(id, std::string(1 << 20, 'a'));
  auto until = std::chrono::steady_clock::now() + 1s;
  while (!connection.expired() && std::chrono::steady_clock::now() < until) std::this_thread::yield();
  CHECK(connection.expired());
  state.front = 19;
  stream.publish(**server, state, AppActivated{19});
  CHECK(read_event(*live)["result"]["seq"].get_number() == 0);
  auto delta = read_event(*live);
  CHECK(delta["params"]["seq"].get_number() == 1);
  CHECK(delta["params"]["focus"]["pid"].get_number() == 19);
}
