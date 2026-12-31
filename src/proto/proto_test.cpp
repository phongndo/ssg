#include "proto/proto.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <format>
#include <memory>

#include "core/text.hpp"

using namespace ssg;
using namespace ssg::proto;

TEST_CASE("requests parse into commands") {
  auto r = parse_request(R"({"jsonrpc":"2.0","id":3,"method":"summon","params":{"app":"md.obsidian"}})");
  REQUIRE(r);
  CHECK(r->id == "3");
  CHECK(std::get<Summon>(r->command).app == "md.obsidian");

  r = parse_request(R"({"jsonrpc":"2.0","id":"x","method":"focus.previous"})");
  REQUIRE(r);
  CHECK(r->id == R"("x")");
  CHECK(std::holds_alternative<FocusPrevious>(r->command));

  // A notification has no id and gets no reply.
  r = parse_request(R"({"jsonrpc":"2.0","method":"ping","extra":true})");
  REQUIRE(r);
  CHECK(r->id.empty());
}

TEST_CASE("bad requests get the matching JSON-RPC error") {
  CHECK(parse_request("{nope").error().code == kParseError);
  CHECK(parse_request(R"({"jsonrpc":"1.0","id":1,"method":"ping"})").error().code == kInvalidRequest);

  auto e = parse_request(R"({"jsonrpc":"2.0","id":4,"method":"fly"})").error();
  CHECK(e.code == kMethodNotFound);
  CHECK(e.id == "4");

  CHECK(parse_request(R"({"jsonrpc":"2.0","id":5,"method":"summon","params":{"ap":"x"}})").error().code ==
        kInvalidParams);
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":5,"method":"summon","params":{}})").error().message.find("app") !=
        std::string::npos);
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":5,"method":"wait.front","params":{"app":"x","timeout_ms":-1}})")
            .error()
            .code == kInvalidParams);
}

TEST_CASE("every method parses its own parameters back") {
  for (const auto& m : methods()) {
    std::string params(m.example);
    auto command = parse_params(m.name, params);
    REQUIRE_MESSAGE(command, m.name);
    CHECK(method_name(*command) == m.name);
    auto again = parse_params(m.name, params_json(*command));
    REQUIRE(again);
    CHECK(params_json(*again) == params_json(*command));
  }
}

TEST_CASE("pause, resume and toggle carry no arguments and return the resulting state") {
  for (auto method : {"pause", "resume", "toggle"}) {
    auto command = parse_request(request_line(3, method, "{}"));
    REQUIRE(command);
    CHECK(method_name(command->command) == method);
    CHECK(params_json(command->command) == "{}");
    auto invalid = parse_params(method, R"({"paused":false})");
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error().code == kInvalidParams);
  }
  CHECK(reply_line("3", PauseStatus{true}) == R"({"jsonrpc":"2.0","id":3,"result":{"paused":true}})");
  CHECK(reply_line("4", PauseStatus{false}) == R"({"jsonrpc":"2.0","id":4,"result":{"paused":false}})");
}

TEST_CASE("explain targets the focused window at dispatch or a positive explicit id") {
  auto by_focus = parse_request(request_line(1, "explain", R"({"focused":true})"));
  REQUIRE(by_focus);
  auto& target = std::get<Explain>(by_focus->command);
  CHECK(target.focused);
  CHECK(target.id == 0);
  CHECK(params_json(by_focus->command) == R"({"focused":true})");
  auto by_id = parse_params("explain", R"({"id":4294967295})");
  REQUIRE(by_id);
  CHECK_FALSE(std::get<Explain>(*by_id).focused);
  CHECK(std::get<Explain>(*by_id).id == UINT32_MAX);
  CHECK(params_json(*by_id) == R"({"id":4294967295})");
  for (auto body : {"{}", R"({"id":0})", R"({"id":-1})", R"({"id":4294967296})", R"({"id":"focused"})",
                    R"({"focused":"true"})", R"({"focused":false})", R"({"id":3,"focused":true})",
                    R"({"id":3,"focused":false})", R"({"id":0,"focused":true})", R"({"focused":true,"extra":1})"}) {
    auto invalid = parse_params("explain", body);
    REQUIRE_MESSAGE(!invalid, body);
    CHECK(invalid.error().code == kInvalidParams);
  }
}

TEST_CASE("state and doctor report pause independently of event tap availability and mode") {
  State state;
  state.paused = true;
  state.caps.event_tap = true;
  state.caps.listen_only = true;
  auto snapshot = state_line("4", state);
  CHECK(snapshot.contains(R"("paused":true)"));
  CHECK(snapshot.contains(R"("event_tap":true)"));
  CHECK(snapshot.contains(R"("listen_only":true)"));
  DoctorReport doctor{state.caps, {}, {}, true};
  doctor.caps.event_tap = false;
  auto report = reply_line("5", doctor);
  CHECK(report.contains(R"("paused":true)"));
  CHECK(report.contains(R"("event_tap":false)"));
  CHECK(report.contains(R"("listen_only":true)"));
  CHECK(state_line("6", State{}).contains(R"("paused":false)"));
  CHECK(reply_line("7", DoctorReport{}).contains(R"("listen_only":false)"));
}

TEST_CASE("replies carry results, and failures become errors with a code") {
  auto line = reply_line("7", Summoned{"md.obsidian", 42, "activate", 9.5});
  CHECK(line ==
        R"({"jsonrpc":"2.0","id":7,"result":{"app":"md.obsidian","pid":42,"via":"activate","latency_ms":9.5}})");
  auto reply = parse_reply(line);
  REQUIRE(reply);
  CHECK(reply->ok);

  reply = parse_reply(reply_line(R"("a")", Failure{"no_previous", "no app named \"x\""}));
  REQUIRE(reply);
  CHECK_FALSE(reply->ok);
  CHECK(reply->code == kCommandFailed);
  CHECK(reply->data_code == "no_previous");
  CHECK(reply->message == R"(no app named "x")");
}

TEST_CASE("the state snapshot lists bindings with their parameters") {
  State state;
  state.apps = {{5, {"md.obsidian", "/Applications/Obsidian.app"}}};
  state.front = 5;
  state.bindings = {{*parse_chord("alt-o"), Summon{"md.obsidian", ""}, "init.lua:2"},
                    {*parse_chord("alt-m"), LuaFunction{1, 1}, "init.lua:3"}};
  auto reply = parse_reply(state_line("1", state));
  REQUIRE(reply);
  CHECK(reply->result.find(
            R"("chord":"alt-o","method":"summon","params":{"app":"md.obsidian","path":"","launch":true})") !=
        std::string::npos);
  CHECK(reply->result.find(R"("chord":"alt-m","method":"lua","params":null,"source":"init.lua:3")") !=
        std::string::npos);
  CHECK(reply->result.find(R"("front":5)") != std::string::npos);
}

TEST_CASE("the state snapshot lists windows, focused windows and screens") {
  State state;
  state.apps = {{5, {"md.obsidian", ""}}};
  state.windows = {{9, 5, "notes", {10, 44, 800, 600}, true, false, false}};
  state.store.set("private-key", "private-value");
  state.reloads.push_back(ReplyTo{42, R"("other-request")"});
  state.focused = {{5, 9}};
  state.screens = {{1, "Built-in", {0, 0, 1728, 1117}, {0, 33, 1728, 1084}}};
  auto line = state_line(R"("query")", state);
  state.windows.front().title = "changed";
  CHECK(line.starts_with(R"({"jsonrpc":"2.0","id":"query","result":)"));
  CHECK_FALSE(line.contains("private-key"));
  CHECK_FALSE(line.contains("private-value"));
  CHECK_FALSE(line.contains("other-request"));
  auto reply = parse_reply(line);
  REQUIRE(reply);
  CHECK(reply->result.find(
            R"("windows":[{"id":9,"pid":5,"title":"notes","frame":{"x":10,"y":44,"w":800,"h":600},"standard":true,)"
            R"("minimized":false,"fullscreen":false,"space":0,"generation":0,)") != std::string::npos);
  CHECK(reply->result.find(R"("focused":{"5":9})") != std::string::npos);
  CHECK(reply->result.find(R"("visible":{"x":0,"y":33,"w":1728,"h":1084})") != std::string::npos);
  // Disengaged optional fields ("front", "summon") are omitted, not written as null.
  CHECK(reply->result.find(R"("front")") == std::string::npos);
  CHECK(reply->result.find(R"("summon")") == std::string::npos);
}

namespace {
// True if the line is safe to send: no raw control bytes and valid UTF-8.
bool clean(std::string_view line) {
  for (unsigned char c : line) {
    if (c < 0x20) return false;
  }
  return valid_utf8(line) == line;
}
}  // namespace

TEST_CASE("replies escape control characters and never echo raw request bytes") {
  CHECK(clean(reply_line("1", Summoned{"a\x01\x1b[31mb", 1, "activate", 1})));
  CHECK(reply_line("1", Summoned{"a\x01", 1, "x", 1}).find("\\u0001") != std::string::npos);
  CHECK(clean(reply_line("1", Failure{"x", "bad \xd9 byte"})));
  CHECK(clean(reply_line("1", Fronted{"\xff\xfe", 1, 0})));

  for (std::string_view bad :
       {std::string_view("\x00\x01garbage", 9), std::string_view("{\"x\":\"\x02\"}"), std::string_view("\xff\xfe{}"),
        std::string_view(R"({"jsonrpc":"2.0","id":1,"method":"summon","params":{"app":"a)"
                         "\x03\"}}")}) {
    auto e = parse_request(bad);
    REQUIRE_FALSE(e);
    CHECK(clean(error_line(e.error().id, e.error().code, e.error().message)));
  }
}

TEST_CASE("request ids are checked and written back canonically") {
  for (std::string_view method : {"ping", R"(p\u0069ng)"}) {
    CAPTURE(method);
    auto request = parse_request(std::format(R"({{"jsonrpc":"2.0","id":"a{}","method":"{}"}})", '\xff', method));
    REQUIRE_FALSE(request);
    CHECK(request.error().id == "null");
    CHECK(clean(error_line(request.error().id, request.error().code, request.error().message)));
  }
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":"a\u00e9","method":"ping"})")->id == R"("aé")");
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":"a\u0001","method":"ping"})")->id == R"("a\u0001")");
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":12345678901234567890,"method":"ping"})")->id == "12345678901234567890");
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":null,"method":"ping"})")->id == "null");
  CHECK(parse_request(R"({"jsonrpc":"2.0","id": -1.5e3 ,"method":"ping"})")->id == "-1.5e3");
  for (std::string_view bad : {"1-2", "1.2.3", "01", "1e", "-", "1.", ".5"}) {
    auto r = parse_request(std::format(R"({{"jsonrpc":"2.0","id":{},"method":"ping"}})", bad));
    CHECK_MESSAGE(!r, bad);
    if (!r) CHECK(r.error().id == "null");
  }
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":[1],"method":"ping"})").error().code == kInvalidRequest);
  CHECK(parse_request(R"({"jsonrpc":"2.0","id":{"a":1},"method":"ping"})").error().code == kInvalidRequest);
}

TEST_CASE("parsers stay inside the bytes they are given") {
  // Found by fuzzing: glaze read one byte past a truncated request. Copy each
  // input to a buffer of exactly its size, so ASan sees any read beyond it.
  for (std::string_view text :
       {R"({"jsonrpc":"2.0","id":"a","method":"summon","params":{"app":"md.obsidian","path"summon})",
        R"({"jsonrpc":"2.0","id":1,"method":"ping"  )", R"({"jsonrpc":"2.0","id":1)", R"({"jsonrpc")", "{", " ",
        R"({"jsonrpc":"2.0","id":1,"result":{"a":1}  )", R"([1, 2)"}) {
    auto exact = std::make_unique<char[]>(text.size());
    std::ranges::copy(text, exact.get());
    std::string_view view(exact.get(), text.size());
    (void)parse_request(view);
    (void)parse_reply(view);
    (void)pretty(view);
    (void)parse_params("summon", view);
  }
  CHECK_FALSE(parse_reply(R"({"jsonrpc":"2.0","id":1,"error":{"code":-01,"message":"bad"}})"));
}

TEST_CASE("explain repairs non-UTF-8 window names and preserves generation precision") {
  auto line = explain_line("\"a\xff\"", "{\"title\":\"\xff\"}", "{\"rule\":\"\xfe\"}");
  CHECK(clean(line));
  CHECK(line == R"({"jsonrpc":"2.0","id":"a�","result":{"window":{"title":"�"},"policy":{"rule":"�"}}})");
  State state;
  Window w{4, 10, "bad\xff", {0, 0, 600, 400}};
  w.generation = 9007199254740993ULL;
  auto json = state_window_json(state, w);
  CHECK(is_valid_utf8(json));
  CHECK(json.contains("9007199254740993"));
  auto focus = parse_params("window.focus", R"({"generation":9007199254740993,"id":4})");
  REQUIRE(focus);
  CHECK(std::get<WindowFocus>(*focus).generation == w.generation);
  auto frame = parse_params("window.frame", R"({"id":4,"generation":9007199254740993,"w":400,"h":400})");
  REQUIRE(frame);
  CHECK(std::get<WindowFrame>(*frame).generation == w.generation);
  auto once = parse_params("subscribe", R"({"channel":"windows","snapshot_only":true})");
  REQUIRE(once);
  CHECK(std::get<Subscribe>(*once).snapshot_only);
}
