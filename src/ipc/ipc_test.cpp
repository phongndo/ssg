#include "ipc/ipc.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <vector>

using namespace ssg;

namespace {
std::string temp_socket() {
  return (std::filesystem::temp_directory_path() / std::format("ssg-ipc-test-{}.sock", getpid())).string();
}
}  // namespace

TEST_CASE("the server answers requests, including bad ones, and refuses a second daemon") {
  std::string path = temp_socket();
  ipc::Server* server_ptr = nullptr;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    // Answer from another thread, as the daemon does.
    std::string line = proto::reply_line(request.id, Pong{std::string(method_name(request.command))});
    server_ptr->send(client, std::move(line));
  });
  REQUIRE_MESSAGE(server, server.error());
  server_ptr = server->get();

  CHECK(ipc::Server::start(path, {}).error().find("already running") != std::string::npos);

  auto client = ipc::Client::connect(path);
  REQUIRE_MESSAGE(client, client.error());
  for (int i = 0; i < 3; ++i) {
    auto reply = client->call(proto::request_line(static_cast<std::uint64_t>(i), "doctor", "{}"));
    REQUIRE_MESSAGE(reply, reply.error());
    CHECK(*reply == std::format(R"({{"jsonrpc":"2.0","id":{},"result":{{"version":"doctor"}}}})", i));
  }

  auto bad = client->call("{broken");
  REQUIRE(bad);
  CHECK(proto::parse_reply(*bad)->code == proto::kParseError);

  server->reset();
  CHECK_FALSE(std::filesystem::exists(path));
  CHECK(ipc::Client::connect(path).error().find("not running") != std::string::npos);
}

TEST_CASE("a file at the socket path that is not a socket is left alone") {
  std::string path = temp_socket() + ".file";
  {
    std::ofstream(path) << "keep me";
  }
  auto result = ipc::Server::start(path, {});
  REQUIRE_FALSE(result);
  CHECK(result.error().find("not a socket") != std::string::npos);
  std::ifstream in(path);
  std::string text;
  std::getline(in, text);
  CHECK(text == "keep me");
  std::filesystem::remove(path);
}

TEST_CASE("an over-long socket path is refused with the limit") {
  auto result = ipc::Server::start("/tmp/" + std::string(200, 'x'), {});
  REQUIRE_FALSE(result);
  CHECK(result.error().find("over the limit") != std::string::npos);
}

TEST_CASE("connections past the limit are turned away and the server keeps answering") {
  std::string path = temp_socket();
  ipc::Server* server_ptr = nullptr;
  auto server = ipc::Server::start(path, [&](std::uint64_t client, const proto::Request& request) {
    server_ptr->send(client, proto::reply_line(request.id, Pong{"x"}));
  });
  REQUIRE(server);
  server_ptr = server->get();

  // On macOS a connect is refused outright, not queued, while the listen
  // backlog is full, which a burst of 300 can do when the server is slow to
  // accept (under sanitizers on a busy runner). Retry until it drains.
  std::vector<ipc::Client> held;
  for (int i = 0; i < 300; ++i) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto c = ipc::Client::connect(path);
    while (!c && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      c = ipc::Client::connect(path);
    }
    REQUIRE_MESSAGE(c, c.error());
    held.push_back(std::move(*c));
  }
  // The first 256 are served; the rest were closed on arrival.
  CHECK(held.front().call(proto::request_line(1, "ping", "{}"), std::chrono::seconds(2)));
  CHECK_FALSE(held.back().call(proto::request_line(1, "ping", "{}"), std::chrono::seconds(2)));
  held.clear();

  // Once the server has seen those clients go, a new one is served again.
  bool served = false;
  for (int attempt = 0; attempt < 50 && !served; ++attempt) {
    auto fresh = ipc::Client::connect(path);
    REQUIRE(fresh);
    served = fresh->call(proto::request_line(2, "ping", "{}"), std::chrono::seconds(2)).has_value();
    if (!served) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(served);
}
