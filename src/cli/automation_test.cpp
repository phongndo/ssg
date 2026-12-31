#include "cli/automation.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <future>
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
  run("explain", {"focused", "7"}, cli::kUsage, "invalid_params");
  run("pause", {"--bogus"}, cli::kUsage, "invalid_params");
  run("unknown", {}, cli::kUsage, "method_not_found");

  std::atomic<ipc::Server*> target = nullptr;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    if (std::holds_alternative<Pause>(request.command))
      target.load()->send(client, proto::error_line(request.id, proto::kCommandFailed, "denied", "denied"));
    else
      target.load()->send(client, "bad reply");
  });
  REQUIRE(server);
  target.store(server->get());
  run("state", {}, cli::kFailed, "transport");
  run("pause", {}, cli::kFailed, "denied");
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
  auto invalid = run(R"({"condition":"window","id":7,"generation":0})", old);
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error().code == "invalid_params");
}

TEST_CASE("MCP negotiates a version, lists a closed set of tools and never answers notifications") {
  cli::McpSession mcp;
  auto request = [&](std::string_view line) {
    auto response = mcp.handle(line);
    CHECK_FALSE(response.contains('\n'));
    auto result = cli::read_object(response);
    REQUIRE_MESSAGE(result, response);
    return *result;
  };
  CHECK(request("invalid").contains("error"));
  CHECK(request(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})").contains("error"));
  auto hello = request(
      R"({"jsonrpc":"2.0","id":18446744073709551615,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})");
  CHECK(hello["id"].get<std::uint64_t>() == UINT64_MAX);
  CHECK(hello["result"]["protocolVersion"].get_string() == "2025-06-18");
  CHECK(hello["result"]["capabilities"].contains("tools"));
  CHECK(mcp.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").empty());
  CHECK(mcp.handle(R"({"jsonrpc":"2.0","method":"tools/call","params":{"name":"ssg_apply"}})").empty());
  std::vector<std::string> cancelled;
  auto notify = [&](std::string_view id) {
    auto line =
        std::format(R"({{"jsonrpc":"2.0","method":"notifications/cancelled","params":{{"requestId":{}}}}})", id);
    CHECK(mcp.handle(line, cli::invoke, {}, [&](std::string_view value) { cancelled.emplace_back(value); }).empty());
  };
  for (auto id : {"null", "false", "{}", "2", R"("2")", R"("a\u0062")"}) notify(id);
  CHECK(cancelled == std::vector<std::string>{"2", R"("2")", R"("ab")"});
  auto catalog = request(R"({"jsonrpc":"2.0","id":"a","method":"tools/list","params":null})");
  CHECK(catalog["id"].get_string() == "a");
  auto& tools = catalog["result"]["tools"].get_array();
  REQUIRE(tools.size() == 11);
  for (const auto& tool : tools) {
    CHECK(tool["name"].get_string().starts_with("ssg_"));
    CHECK_FALSE(tool["inputSchema"]["additionalProperties"].get_boolean());
  }
  CHECK(request(R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"shell.run"}})").contains("error"));
  CHECK(request(R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"ssg_focus"}})").contains("error"));
  CHECK(
      request(
          R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"ssg_summon","arguments":{"app":"X","path":"/tmp"}}})")
          .contains("error"));
  CHECK(request(R"({"jsonrpc":"2.0","id":12,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})")
            .contains("error"));
  CHECK(request(R"({"jsonrpc":"2.0","id":13,"method":"ping"})").contains("result"));
}

TEST_CASE("MCP checks the whole plan, defaults to preview and exposes partial failures") {
  cli::McpSession mcp;
  REQUIRE_FALSE(
      mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})")
          .empty());
  REQUIRE(mcp.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").empty());
  auto run = [&](std::string_view name, std::string_view args) {
    auto response = mcp.handle(
        std::format(R"({{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{{"name":"{}","arguments":{}}}}})", name,
                    args),
        [](std::string_view method, const cli::Json& params) -> cli::AutomationResult {
          if (method == "apply" && !params["dry_run"].get_boolean()) return cli::Json{{"complete", false}};
          return params;
        });
    auto result = cli::read_object(response);
    REQUIRE_MESSAGE(result, response);
    return *result;
  };
  CHECK(run("ssg_apply", R"({"dry_run":null,"focus":{"id":1}})").contains("error"));
  CHECK(run("ssg_apply", R"({"dry_run":false,"frames":[{"id":1,"w":50,"h":20}]})").contains("error"));
  CHECK(run("ssg_apply", R"({"focus":{"id":1,"generation":0}})").contains("error"));
  CHECK(run("ssg_wait", R"({"condition":"unknown","id":1})").contains("error"));
  CHECK(run("ssg_wait", R"({"condition":"window","id":1,"timeout_ms":60001})").contains("error"));
  CHECK(run("ssg_wait", R"({"condition":"window","id":1,"generation":0})").contains("error"));
  auto wait = run("ssg_wait", R"({"condition":"absent","id":7,"generation":10})");
  REQUIRE(wait.contains("result"));
  CHECK(wait["result"]["content"][0]["text"].get_string().contains(R"("generation":10)"));
  CHECK(run("ssg_summon", R"({"app":"example","launch":"false"})").contains("error"));
  CHECK(run("ssg_desktop", "null").contains("result"));
  CHECK(run("ssg_explain", R"({"focused":true})").contains("result"));
  CHECK(run("ssg_explain", R"({"id":3})").contains("result"));
  CHECK(run("ssg_explain", "{}").contains("error"));
  CHECK(run("ssg_explain", R"({"id":3,"focused":true})").contains("error"));
  CHECK(run("ssg_explain", R"({"focused":false})").contains("error"));
  CHECK(run("ssg_explain", R"({"id":4294967296})").contains("error"));
  CHECK(run("ssg_pause", "{}").contains("result"));
  CHECK(run("ssg_resume", "{}").contains("result"));
  CHECK(run("ssg_pause", R"({"paused":false})").contains("error"));
  CHECK(run("ssg_toggle", "{}").contains("error"));
  auto preview = run("ssg_apply", R"({"frames":[{"id":10,"generation":99,"x":-100,"y":20,"w":800,"h":600}]})");
  REQUIRE(preview.contains("result"));
  CHECK_FALSE(preview["result"]["isError"].get_boolean());
  CHECK(preview["result"]["content"][0]["text"].get_string().contains(R"("dry_run":true)"));
  auto apply = run("ssg_apply", R"({"dry_run":false,"focus":{"id":1}})");
  REQUIRE(apply.contains("result"));
  CHECK(apply["result"]["isError"].get_boolean());
  CHECK(apply["result"]["content"][0]["text"].get_string() == R"({"complete":false})");
  auto summon = run("ssg_summon", R"({"app":"example"})");
  REQUIRE(summon.contains("result"));
  CHECK(summon["result"]["content"][0]["text"].get_string().contains(R"("launch":false)"));
}

TEST_CASE("MCP stdio keeps ping responsive and bounds outstanding calls through EOF") {
  using namespace std::chrono;
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-mcp-{}.sock", getpid())).string();
  std::atomic<int> calls = 0;
  auto server = ipc::Server::start(path, [&](std::uint64_t, const proto::Request&) {
    ++calls;  // Leave each socket waiting until the host disconnects.
  });
  REQUIRE(server);
  std::string input = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})"
                      "\n"
                      R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
                      "\n";
  for (int i = 2; i <= 6; ++i) {
    input += proto::request_line(static_cast<std::uint64_t>(i), "tools/call",
                                 R"({"name":"ssg_wait","arguments":{"condition":"focus","id":3,"timeout_ms":60000}})") +
             "\n";
  }
  input += R"({"jsonrpc":"2.0","id":7,"method":"ping"})";
  std::unique_ptr<std::FILE, decltype(&std::fclose)> output(std::tmpfile(), std::fclose);
  REQUIRE(output);
  int fd[2];
  REQUIRE(pipe(fd) == 0);
  REQUIRE(write(fd[1], input.data(), input.size()) == static_cast<ssize_t>(input.size()));
  close(fd[1]);
  auto started = steady_clock::now();
  auto status = cli::serve_mcp(fd[0], output.get(), path);
  close(fd[0]);
  CHECK(status == cli::kOk);
  CHECK(steady_clock::now() - started < 3s);
  CHECK(calls.load() == 4);
  REQUIRE(std::fseek(output.get(), 0, SEEK_SET) == 0);
  char line[1024];
  REQUIRE(std::fgets(line, sizeof line, output.get()));
  CHECK(std::string_view(line).contains("protocolVersion"));
  REQUIRE(std::fgets(line, sizeof line, output.get()));
  CHECK(std::string_view(line).contains("busy"));
  REQUIRE(std::fgets(line, sizeof line, output.get()));
  CHECK(std::string_view(line).contains(R"("id":7,"result":{})"));
}

TEST_CASE("MCP stdio cancellation makes room for a new call in the same read, even with id reuse") {
  using namespace std::chrono;
  auto path = (std::filesystem::temp_directory_path() / std::format("ssg-cancel-{}.sock", getpid())).string();
  std::atomic<ipc::Server*> target = nullptr;
  int pending = 0;
  std::promise<void> waiting;
  std::promise<void> answered;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    if (std::holds_alternative<Subscribe>(request.command)) {
      if (++pending == 4) waiting.set_value();
      return;  // Simulate an unresponsive daemon for all four waits.
    }
    if (std::holds_alternative<Doctor>(request.command)) {
      target.load()->send(client, proto::reply_line(request.id, DoctorReport{}));
      answered.set_value();
    }
  });
  REQUIRE(server);
  target.store(server->get());
  std::string input = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})"
                      "\n"
                      R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
                      "\n";
  for (std::uint64_t i = 2; i <= 5; ++i)
    input += proto::request_line(i, "tools/call",
                                 R"({"name":"ssg_wait","arguments":{"condition":"focus","id":3,"timeout_ms":60000}})") +
             "\n";
  std::unique_ptr<std::FILE, decltype(&std::fclose)> output(std::tmpfile(), std::fclose);
  REQUIRE(output);
  int fd[2];
  REQUIRE(pipe(fd) == 0);
  REQUIRE(write(fd[1], input.data(), input.size()) == static_cast<ssize_t>(input.size()));
  auto bridge = std::async(std::launch::async, [&] { return cli::serve_mcp(fd[0], output.get(), path); });
  CHECK(waiting.get_future().wait_for(2s) == std::future_status::ready);
  constexpr std::string_view cancel =
      R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":2,"reason":"done"}})"
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ssg_capabilities"}})"
      "\n";
  CHECK(write(fd[1], cancel.data(), cancel.size()) == static_cast<ssize_t>(cancel.size()));
  CHECK(answered.get_future().wait_for(2s) == std::future_status::ready);
  close(fd[1]);
  CHECK(bridge.get() == cli::kOk);
  close(fd[0]);
  REQUIRE(std::fseek(output.get(), 0, SEEK_SET) == 0);
  char line[2048];
  REQUIRE(std::fgets(line, sizeof line, output.get()));
  CHECK(std::string_view(line).contains("protocolVersion"));
  REQUIRE(std::fgets(line, sizeof line, output.get()));
  auto reply = cli::read_object(line);
  REQUIRE_MESSAGE(reply, line);
  CHECK((*reply)["id"].get<std::uint64_t>() == 2);
  REQUIRE(reply->contains("result"));
  CHECK_FALSE((*reply)["result"]["isError"].get_boolean());
  CHECK((*reply)["result"]["content"][0]["text"].get_string().contains("caps"));
  CHECK(std::fgetc(output.get()) == EOF);
}
