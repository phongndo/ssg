#include "cli/automation.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <memory>
#include <vector>

using namespace ssg;

TEST_CASE("JSON method and subscription failures are one parseable error with the normal exit status") {
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-cli-{}.sock", getpid())).string();
  auto run = [&](std::string_view method, std::vector<std::string> args, int status, std::string_view code) {
    CAPTURE(method);
    args.emplace_back("--json");  // even local errors before this option are JSON
    std::vector<char*> argv;
    argv.reserve(args.size());
    for (auto& value : args) argv.push_back(value.data());
    std::unique_ptr<std::FILE, decltype(&std::fclose)> output(std::tmpfile(), std::fclose);
    REQUIRE(output);
    int rc = method == "subscribe" ? cli::run_subscribe(argv, path, output.get())
                                   : cli::run_method(method, argv, path, output.get());
    CHECK(rc == status);
    REQUIRE(std::fseek(output.get(), 0, SEEK_SET) == 0);
    char line[1024];
    REQUIRE(std::fgets(line, sizeof line, output.get()));
    auto reply = proto::parse_reply(line);
    REQUIRE_MESSAGE(reply, line);
    CHECK_FALSE(reply->ok);
    CHECK(reply->data_code == code);
    CHECK(std::fgetc(output.get()) == EOF);
  };
  run("explain", {"focused"}, cli::kNotRunning, "not_running");
  run("pause", {}, cli::kNotRunning, "not_running");
  run("state", {}, cli::kNotRunning, "not_running");
  run("subscribe", {"channel=windows"}, cli::kNotRunning, "not_running");
  run("subscribe", {"focus", "channel=windows"}, cli::kUsage, "invalid_params");
  run("subscribe", {"channel=bad"}, cli::kUsage, "invalid_params");
  run("window.focus", {"invalid"}, cli::kUsage, "invalid_params");
  run("window.focus", {"42@7"}, cli::kNotRunning, "not_running");
  run("window.focus", {"ref=42@7"}, cli::kNotRunning, "not_running");
  run("window.focus", {"ref=42"}, cli::kUsage, "invalid_params");
  run("window.focus", {"ref=42@7", "id=42"}, cli::kUsage, "invalid_params");
  run("window.frame", {"ref=42@7", "generation=8"}, cli::kUsage, "invalid_params");
  run("window.focus", {"42@0"}, cli::kUsage, "invalid_params");
  run("window.focus", {"42@7", "generation=0"}, cli::kUsage, "invalid_params");
  run("window.frame", {"id=21", "42@7"}, cli::kUsage, "invalid_params");
  run("explain", {"focused", "7"}, cli::kUsage, "invalid_params");
  run("pause", {"--bogus"}, cli::kUsage, "invalid_params");
  run("unknown", {}, cli::kUsage, "method_not_found");

  std::atomic<ipc::Server*> target = nullptr;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    if (auto* w = std::get_if<WindowFocus>(&request.command); w && w->id == 42 && w->generation == 7)
      target.load()->send(client, proto::error_line(request.id, proto::kCommandFailed, "test", "parsed_focus"));
    else if (auto* f = std::get_if<WindowFrame>(&request.command); f && f->id == 42 && f->generation == 7)
      target.load()->send(client, proto::error_line(request.id, proto::kCommandFailed, "test", "parsed_frame"));
    else if (std::holds_alternative<Pause>(request.command))
      target.load()->send(client, proto::error_line(request.id, proto::kCommandFailed, "denied", "denied"));
    else
      target.load()->send(client, "bad reply");
  });
  REQUIRE(server);
  target.store(server->get());
  run("state", {}, cli::kFailed, "transport");
  run("pause", {}, cli::kFailed, "denied");
  run("window.focus", {"ref=42@7"}, cli::kFailed, "parsed_focus");
  run("window.frame", {"ref=42@7", "x=-1", "y=1", "w=30", "h=60"}, cli::kFailed, "parsed_frame");
}

TEST_CASE("automation windows filter keeps exact integers and intersects all fields") {
  auto snapshot = cli::read_object(R"({"revision":123,"windows":[
    {"id":1,"generation":18446744073709551615,"pid":4,"app":"finder","space":8,"focused":true},
    {"id":2,"generation":22,"pid":4,"app":"finder","space":8,"focused":false},
    {"id":3,"generation":23,"pid":5,"app":"notes","space":9,"focused":true}]})");
  REQUIRE(snapshot);
  auto filter = cli::read_object(R"({"app":"finder","focused":true,"space":8})");
  REQUIRE(filter);
  auto result = cli::filter_windows(*snapshot, *filter);
  REQUIRE(result);
  auto& rows = (*result)["windows"].get_array();
  REQUIRE(rows.size() == 1);
  CHECK(rows.front()["generation"].get<std::uint64_t>() == UINT64_MAX);
  CHECK((*result)["revision"].get<std::uint64_t>() == 123);
  CHECK_FALSE(cli::filter_windows(*snapshot, cli::Json{{"pid", "4"}}));
  CHECK_FALSE(cli::filter_windows(*snapshot, cli::Json{{"bogus", true}}));
  CHECK_FALSE(cli::read_object("{}\n{}"));
  CHECK_FALSE(cli::read_object("[]"));
  CHECK_FALSE(cli::read_object("{\"frames\":[}"));
  CHECK_FALSE(cli::read_object("{\"title\":\"\xff\"}"));
}

TEST_CASE("automation capabilities keep pause and tap state without exposing configuration") {
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-caps-{}.sock", getpid())).string();
  std::atomic<ipc::Server*> target = nullptr;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    if (!std::holds_alternative<Doctor>(request.command)) {
      target.load()->send(client, proto::error_line(request.id, proto::kMethodNotFound, "expected doctor"));
      return;
    }
    DoctorReport report;
    report.paused = true;
    report.caps.listen_only = true;
    report.caps.event_tap = false;
    report.config.path = "private config";
    target.load()->send(client, proto::reply_line(request.id, report));
  });
  REQUIRE(server);
  target.store(server->get());
  auto status = cli::invoke_at(path, "capabilities", cli::Json::object_t{});
  REQUIRE(status);
  CHECK((*status)["paused"].get_boolean());
  CHECK((*status)["caps"]["listen_only"].get_boolean());
  CHECK_FALSE((*status)["caps"]["event_tap"].get_boolean());
  CHECK_FALSE(status->contains("config"));
  CHECK_FALSE(status->contains("findings"));
}

TEST_CASE("automation waits use the initial snapshot, ordered deltas and one deadline") {
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-wait-{}.sock", getpid())).string();
  auto run = [&](std::string_view parameters, std::string_view snapshot, std::string_view delta = {}) {
    std::atomic<ipc::Server*> target = nullptr;
    auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
      if (!std::holds_alternative<Subscribe>(request.command)) return;
      target.load()->send(client, std::format(R"({{"jsonrpc":"2.0","id":{},"result":{}}})", request.id, snapshot));
      if (!delta.empty())
        target.load()->send(client, std::format(R"({{"jsonrpc":"2.0","method":"event","params":{}}})", delta));
    });
    REQUIRE(server);
    target.store(server->get());
    auto args = cli::read_object(parameters);
    REQUIRE(args);
    return cli::invoke_at(path, "wait", *args);
  };
  auto inventory = R"({"type":"snapshot","seq":0,"windows":[{"id":7}]})";
  auto present = run(R"({"condition":"window","id":7})", inventory);
  REQUIRE(present);
  CHECK((*present)["seq"].get<std::uint64_t>() == 0);
  auto absent =
      run(R"({"condition":"absent","id":7})", inventory, R"({"type":"delta","seq":1,"windows":{"removed":[7]}})");
  REQUIRE(absent);
  CHECK((*absent)["seq"].get<std::uint64_t>() == 1);
  auto focus = R"({"type":"snapshot","seq":0,"focus":{"id":3}})";
  auto selected = run(R"({"condition":"focus","id":7})", focus, R"({"type":"delta","seq":1,"focus":{"id":7}})");
  REQUIRE(selected);
  CHECK((*selected)["seq"].get<std::uint64_t>() == 1);
  auto gap = run(R"({"condition":"focus","id":7})", focus, R"({"type":"delta","seq":2,"focus":{"id":7}})");
  REQUIRE_FALSE(gap);
  CHECK(gap.error().code == "resync");
  auto timeout = run(R"({"condition":"focus","id":7,"timeout_ms":30})", focus);
  REQUIRE_FALSE(timeout);
  CHECK(timeout.error().code == "timeout");

  auto old = R"({"type":"snapshot","seq":0,"windows":[{"id":7,"generation":10}]})";
  auto replacement = R"({"type":"delta","seq":1,"windows":{"upsert":[{"id":7,"generation":11}],"removed":[]}})";
  auto replaced = run(R"({"condition":"absent","id":7,"generation":10})", old, replacement);
  REQUIRE(replaced);
  CHECK((*replaced)["seq"].get<std::uint64_t>() == 1);
  CHECK((*replaced)["generation"].get<std::uint64_t>() == 10);
  auto appeared = run(R"({"condition":"window","id":7,"generation":11})", old, replacement);
  REQUIRE(appeared);
  CHECK((*appeared)["seq"].get<std::uint64_t>() == 1);
  auto not_yet = run(R"({"condition":"absent","id":7,"generation":11})", old);
  REQUIRE(not_yet);
  CHECK((*not_yet)["seq"].get<std::uint64_t>() == 0);
  auto unqualified = run(R"({"condition":"absent","id":7,"timeout_ms":30})", old, replacement);
  REQUIRE_FALSE(unqualified);
  CHECK(unqualified.error().code == "timeout");
  auto same =
      run(R"({"condition":"absent","id":7,"generation":10,"timeout_ms":30})", old,
          R"({"type":"delta","seq":1,"windows":{"upsert":[{"id":7,"generation":10},{"id":8,"generation":11}]}})");
  REQUIRE_FALSE(same);
  CHECK(same.error().code == "timeout");
  auto refocused = run(R"({"condition":"focus","id":7,"generation":18446744073709551615})",
                       R"({"type":"snapshot","seq":0,"focus":{"id":7,"generation":10}})",
                       R"({"type":"delta","seq":1,"focus":{"id":7,"generation":18446744073709551615}})");
  REQUIRE(refocused);
  CHECK((*refocused)["seq"].get<std::uint64_t>() == 1);
  CHECK((*refocused)["generation"].get<std::uint64_t>() == UINT64_MAX);
  const auto app =
      R"({"type":"snapshot","seq":0,"windows":[{"id":7,"generation":10,"app":"editor","frame":{"x":0,"y":1,"w":100,"h":99}}]})";
  const auto shifted =
      R"({"type":"delta","seq":1,"windows":{"upsert":[{"id":7,"generation":10,"app":"editor","frame":{"x":2,"y":1,"w":100,"h":99}}]}})";
  auto moved = run(R"({"condition":"frame","id":7,"generation":10,"frame":{"x":3,"y":1,"w":100,"h":99},"tolerance":1})",
                   app, shifted);
  REQUIRE(moved);
  CHECK((*moved)["seq"].as<int>() == 1);
  CHECK((*moved)["actual"]["x"].as<int>() == 2);
  auto stable = run(R"({"condition":"settled","id":7,"generation":10,"quiet_ms":15})", app, shifted);
  REQUIRE(stable);
  CHECK((*stable)["actual"]["x"].as<int>() == 2);
  auto reused = run(R"({"condition":"settled","id":7,"generation":10,"quiet_ms":15})", app, replacement);
  REQUIRE_FALSE(reused);
  CHECK(reused.error().code == "stale_window");
  auto busy =
      run(R"({"condition":"settled","quiet_ms":100,"timeout_ms":20})", R"({"type":"snapshot","seq":0,"revision":123})");
  REQUIRE_FALSE(busy);
  CHECK(busy.error().code == "timeout");
  auto same_app = run(R"({"condition":"window","app":"editor","new":true,"timeout_ms":20})", app, shifted);
  REQUIRE_FALSE(same_app);
  CHECK(same_app.error().code == "timeout");
  auto new_window = run(R"({"condition":"window","app":"editor","new":true})", app,
                        R"({"type":"delta","seq":1,"windows":{"upsert":[{"id":7,"generation":11,"app":"editor"}]}})");
  REQUIRE(new_window);
  CHECK((*new_window)["ref"].get_string() == "7@11");
  auto invalid = run(R"({"condition":"window","id":7,"generation":0})", old);
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error().code == "invalid_params");
}

namespace {

cli::AutomationResult api(const std::string& socket, std::vector<std::string> args) {
  std::vector<char*> argv;
  argv.reserve(args.size());
  for (auto& arg : args) argv.push_back(arg.data());
  return cli::api_arguments(argv, socket);
}

}  // namespace

TEST_CASE("API discovery is offline and describes every operation") {
  const auto list = api("", {"list"});
  REQUIRE(list);
  const auto& entries = (*list)["operations"].get_array();
  REQUIRE(entries.size() == 17);
  for (const auto& entry : entries) {
    const auto& name = entry["name"].get_string();
    CAPTURE(name);
    auto info = api("", {"describe", name});
    REQUIRE(info);
    CHECK((*info)["name"].get_string() == name);
    CHECK((*info)["readOnly"].get_boolean() == entry["readOnly"].get_boolean());
    CHECK_FALSE((*info)["inputSchema"]["additionalProperties"].get_boolean());
  }
  auto unknown = api("", {"call", "shell.run"});
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().code == "method_not_found");
}

TEST_CASE("API rejects invalid arguments before attempting to connect") {
  auto bad = [](const char* operation, const char* input) {
    CAPTURE(operation);
    CAPTURE(input);
    auto result = api("", {"call", operation, input});
    REQUIRE_FALSE(result);
    CHECK(result.error().exit_code == cli::kUsage);
    CHECK(result.error().rpc_code == proto::kInvalidParams);
    CHECK(result.error().code == "invalid_params");
  };
  for (auto input : {R"({"ref":"10"})", R"({"app":""})", R"({"title":"private"})"}) bad("space", input);
  for (auto input :
       {R"({"targets":["42@7"]})", R"({"screen":1,"targets":[]})", R"({"screen":1,"targets":["42"]})",
        R"({"screen":1,"targets":["42@7"],"gap":-1})", R"({"screen":1,"targets":["42@7"],"dry_run":false})"})
    bad("tile", input);
  for (auto input : {R"({"ref":"1@0"})", R"({"ref":"1@2","id":1})", R"({"ref":"1@2","generation":2})",
                     R"({"ref":"1@2","id":1,"generation":2})", R"({"generation":2})", "{}", "null"})
    bad("window.focus", input);
  bad("window.frame", R"({"ref":"1@2","id":1,"x":0,"y":0,"w":2,"h":2})");
  bad("window.frame", R"({"ref":"1@2","x":-100001,"y":0,"w":2,"h":2})");
  bad("window.frame", R"({"ref":"1@2","x":0,"y":0,"w":2,"h":0.5})");
  for (auto input :
       {"{}", R"({"frames":[]})", R"({"dry_run":null,"focus":{"id":1}})", R"({"focus":{"id":1,"generation":0}})",
        R"({"dry_run":false,"frames":[{"id":1,"w":50,"h":20}]})", R"({"frames":[{"id":1,"x":0,"y":0,"w":0,"h":20}]})",
        R"({"frames":[{"id":1,"x":0,"y":100001,"w":1,"h":20}]})"})
    bad("apply", input);
  bad("wait", R"({"condition":"window","ref":"1@2","id":1})");
  bad("wait", R"({"condition":"window","id":1,"timeout_ms":60001})");
  bad("wait", R"({"condition":"unknown","id":1})");
  bad("wait", R"({"condition":"window","id":1,"generation":0})");
  bad("summon", R"({"app":"","launch":true})");
  bad("summon", R"({"app":"X","launch":"false"})");
  bad("summon", R"({"app":"X","path":"/tmp"})");
  bad("pause", R"({"paused":false})");
  for (auto input : {"{}", R"({"id":3,"focused":true})", R"({"focused":false})", R"({"id":4294967296})"})
    bad("explain", input);
}

TEST_CASE("API normalizes refs, defaults to preview and preserves daemon failures") {
  const auto path = (std::filesystem::temp_directory_path() / std::format("ssg-api-{}.sock", getpid())).string();
  std::atomic<ipc::Server*> target = nullptr;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    const auto& cmd = request.command;
    auto send = [&](std::string line) { target.load()->send(client, std::move(line)); };
    if (auto* p = std::get_if<Apply>(&cmd))
      return send(proto::reply_line(request.id, Applied{p->revision, p->dry_run, p->dry_run}));
    if (auto* f = std::get_if<WindowFocus>(&cmd); f && f->id == 42 && f->generation == UINT64_MAX)
      return send(proto::error_line(request.id, proto::kCommandFailed, "changed", "stale_window"));
    if (auto* s = std::get_if<Summon>(&cmd); s && !s->launch)
      return send(proto::error_line(request.id, proto::kInvalidParams, "invalid app"));
    send(proto::error_line(request.id, proto::kCommandFailed, "unexpected command"));
  });
  REQUIRE(server);
  target.store(server->get());
  auto preview =
      api(path, {"call", "apply", R"({"revision":42,"frames":[{"id":1,"x":-100000,"y":0,"w":1,"h":100000}]})"});
  REQUIRE(preview);
  CHECK((*preview)["dry_run"].get_boolean());
  CHECK((*preview)["revision"].as<int>() == 42);
  CHECK_FALSE(cli::incomplete(*preview));
  auto applied = api(path, {"call", "apply", R"({"dry_run":false,"frames":[],"focus":{"id":1}})"});
  REQUIRE(applied);
  CHECK_FALSE((*applied)["dry_run"].get_boolean());
  CHECK(cli::incomplete(*applied));
  auto stale = api(path, {"call", "window.focus", R"({"ref":"42@18446744073709551615"})"});
  REQUIRE_FALSE(stale);
  CHECK(stale.error().code == "stale_window");
  auto invalid = api(path, {"call", "summon", R"({"app":"editor"})"});
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error().exit_code == cli::kUsage);
  CHECK(invalid.error().code == "invalid_params");
}
