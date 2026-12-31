#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "proto/proto.hpp"

namespace ssg::ipc {

// $SSG_SOCKET, else ~/Library/Application Support/ssg/ssg.sock on macOS (macOS
// cleans /tmp) or $XDG_RUNTIME_DIR/ssg.sock elsewhere.
std::string default_socket_path();

// Serves JSON-RPC on a unix socket from its own thread. It reads and parses
// requests there and answers malformed ones itself, so a slow or broken client
// never holds up the daemon's main thread.
class Server {
 public:
  // Called on the server's thread for each well-formed request.
  using OnRequest = std::function<void(std::uint64_t client, proto::Request request)>;

  // Fails if the path is too long, cannot be bound, or another ssg is
  // already listening on it.
  static std::expected<std::unique_ptr<Server>, std::string> start(const std::string& path, OnRequest on_request);

  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // Queues one reply line for a client. Safe from any thread. A client that
  // has gone, or has stopped reading, is dropped.
  void send(std::uint64_t client, std::string line);

  // Expires on disconnect. Subscribers can retire their state without
  // locking the socket server on each dispatch, even on quiet channels.
  std::weak_ptr<const void> lifetime(std::uint64_t client);

  struct Impl;

 private:
  explicit Server(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// A connection to the daemon that sends requests one at a time.
class Client {
 public:
  static constexpr std::string_view kTimeout = "no reply from ssg in time";
  static std::expected<Client, std::string> connect(const std::string& path);

  Client(Client&& other) noexcept;
  Client& operator=(Client&& other) noexcept;
  ~Client();

  // Wake a pending call on shutdown. Safe from another thread while this
  // connection remains alive and is not moved.
  void interrupt() const noexcept;

  // Sends a request line and waits for the reply line.
  std::expected<std::string, std::string> call(std::string_view line,
                                               std::chrono::milliseconds timeout = std::chrono::seconds(75));

  // The halves of call, for pipelining: the daemon answers a connection's
  // requests in order, except those that wait (summon, wait.front).
  std::expected<void, std::string> send(std::string_view line);
  std::expected<std::string, std::string> receive(std::chrono::milliseconds timeout = std::chrono::seconds(75));

 private:
  explicit Client(int fd) : fd_(fd) {}
  int fd_ = -1;
  std::string buffer_;
  std::size_t read_pos_ = 0;
  std::size_t scan_pos_ = 0;  // already checked [read_pos_, scan_pos_) for newlines
  std::chrono::milliseconds rcv_timeout_{-1};
};

}  // namespace ssg::ipc
