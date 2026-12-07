#include "ipc/ipc.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ssg::ipc {
namespace {

// A client may not send a request line longer than this, nor leave more
// than this many reply bytes unread.
constexpr std::size_t kMaxLine = 1 << 20;
constexpr std::size_t kMaxBacklog = 4 << 20;
// More clients than this are turned away, so a flood of connections cannot
// use up the daemon's file descriptors.
constexpr std::size_t kMaxClients = 256;

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

std::string errno_text() {
  return std::strerror(errno);
}

void set_flags(int fd) {
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

std::expected<sockaddr_un, std::string> address(const std::string& path) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof addr.sun_path) {
    return std::unexpected(std::format("the socket path is {} bytes, over the limit of {}: {}", path.size(),
                                       sizeof addr.sun_path - 1, path));
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  return addr;
}

// The user id of the process at the other end of a unix socket.
std::optional<uid_t> peer_uid(int fd) {
#ifdef __APPLE__
  uid_t uid = 0;
  gid_t gid = 0;
  if (getpeereid(fd, &uid, &gid) != 0) return std::nullopt;
  return uid;
#else
  ucred cred{};
  socklen_t len = sizeof cred;
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) return std::nullopt;
  return cred.uid;
#endif
}

int connect_to(const sockaddr_un& addr) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

}  // namespace

std::string default_socket_path() {
  if (const char* path = std::getenv("SSG_SOCKET"); path && *path) return path;
  const char* home = std::getenv("HOME");
#ifdef __APPLE__
  return std::format("{}/Library/Application Support/ssg/ssg.sock", home ? home : "");
#else
  if (const char* run = std::getenv("XDG_RUNTIME_DIR"); run && *run) return std::format("{}/ssg.sock", run);
  return std::format("{}/.cache/ssg/ssg.sock", home ? home : "");
#endif
}

struct Server::Impl {
  struct Conn {
    int fd = -1;
    std::string in;
    std::string out;
  };

  std::string path;
  OnRequest on_request;
  int listen_fd = -1;
  int spare_fd = -1;
  int wake[2] = {-1, -1};
  std::thread thread;
  std::atomic<bool> stopping{false};

  std::mutex mutex;  // guards outbox
  std::vector<std::pair<std::uint64_t, std::string>> outbox;

  // Owned by the server thread.
  std::unordered_map<std::uint64_t, Conn> conns;
  std::uint64_t next_client = 1;

  void run() {
    std::vector<pollfd> fds;
    std::vector<std::uint64_t> ids;
    while (!stopping.load()) {
      fds.clear();
      ids.clear();
      fds.push_back({wake[0], POLLIN, 0});
      fds.push_back({listen_fd, POLLIN, 0});
      for (auto& [id, conn] : conns) {
        short events = POLLIN;
        if (!conn.out.empty()) events |= POLLOUT;
        fds.push_back({conn.fd, events, 0});
        ids.push_back(id);
      }
      if (poll(fds.data(), static_cast<nfds_t>(fds.size()), -1) < 0) {
        if (errno == EINTR) continue;
        break;
      }

      if (fds[0].revents & POLLIN) {
        char drain[64];
        while (read(wake[0], drain, sizeof drain) > 0) {
        }
        take_outbox();
      }
      if (fds[1].revents & POLLIN) accept_all();
      for (std::size_t i = 2; i < fds.size(); ++i) {
        std::uint64_t id = ids[i - 2];
        short revents = fds[i].revents;
        if (revents & (POLLIN | POLLHUP | POLLERR)) {
          if (!read_from(id)) continue;
        }
        if (revents & POLLOUT) flush(id);
      }
    }
    for (auto& [id, conn] : conns) close(conn.fd);
    conns.clear();
  }

  void accept_all() {
    while (true) {
      int fd = accept(listen_fd, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE) shed_one();
        return;
      }
      // The socket is the user's alone (mode 0700); check the peer as well,
      // in case its permissions are ever loosened.
      if (peer_uid(fd) != geteuid() || conns.size() >= kMaxClients) {
        close(fd);
        continue;
      }
      set_flags(fd);
      conns.emplace(next_client++, Conn{fd, {}, {}});
    }
  }

  // Out of descriptors: accept and close one pending connection using the
  // descriptor kept spare for this, so the listening socket stops reporting
  // readable and poll does not spin.
  void shed_one() {
    if (spare_fd < 0) return;
    close(spare_fd);
    int fd = accept(listen_fd, nullptr, nullptr);
    if (fd >= 0) close(fd);
    spare_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  }

  void drop(std::uint64_t id) {
    auto it = conns.find(id);
    if (it == conns.end()) return;
    close(it->second.fd);
    conns.erase(it);
  }

  // Reads what the client sent and handles each complete line. Returns false
  // if the client was dropped.
  bool read_from(std::uint64_t id) {
    auto found = conns.find(id);
    if (found == conns.end()) return false;  // dropped earlier in this pass
    Conn& conn = found->second;
    char buf[16384];
    // Read at most a line's worth per pass, so a client that keeps writing
    // cannot grow its buffer without bound or hold up the others; poll
    // reports the rest next pass.
    std::size_t budget = kMaxLine + sizeof buf;
    while (budget > 0) {
      ssize_t n = read(conn.fd, buf, sizeof buf);
      if (n > 0) {
        conn.in.append(buf, static_cast<std::size_t>(n));
        budget -= std::min(budget, static_cast<std::size_t>(n));
        continue;
      }
      if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        drop(id);
        return false;
      }
      break;
    }

    std::size_t start = 0;
    for (std::size_t nl; (nl = conn.in.find('\n', start)) != std::string::npos; start = nl + 1) {
      std::string_view line(conn.in.data() + start, nl - start);
      if (line.empty() || line == "\r") continue;
      auto request = proto::parse_request(line);
      if (request) {
        on_request(id, std::move(*request));
      } else {
        queue(conn, proto::error_line(request.error().id, request.error().code, request.error().message));
      }
    }
    conn.in.erase(0, start);
    if (conn.in.size() > kMaxLine) {
      drop(id);
      return false;
    }
    flush(id);
    return conns.contains(id);
  }

  void queue(Conn& conn, std::string_view line) {
    conn.out += line;
    conn.out += '\n';
  }

  void take_outbox() {
    std::vector<std::pair<std::uint64_t, std::string>> batch;
    {
      std::lock_guard lock(mutex);
      batch.swap(outbox);
    }
    for (auto& [id, line] : batch) {
      auto it = conns.find(id);
      if (it == conns.end()) continue;
      queue(it->second, line);
      flush(id);
    }
  }

  void flush(std::uint64_t id) {
    auto it = conns.find(id);
    if (it == conns.end()) return;
    Conn& conn = it->second;
    while (!conn.out.empty()) {
      ssize_t n = ::send(conn.fd, conn.out.data(), conn.out.size(), kSendFlags);
      if (n > 0) {
        conn.out.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
      drop(id);
      return;
    }
    if (conn.out.size() > kMaxBacklog) drop(id);
  }

  void wake_up() {
    char byte = 1;
    (void)!write(wake[1], &byte, 1);
  }
};

std::expected<std::unique_ptr<Server>, std::string> Server::start(const std::string& path, OnRequest on_request) {
  auto addr = address(path);
  if (!addr) return std::unexpected(addr.error());

  std::error_code ec;
  auto dir = std::filesystem::path(path).parent_path();
  std::filesystem::create_directories(dir, ec);
  if (ec) return std::unexpected(std::format("cannot create {}: {}", dir.string(), ec.message()));

  // Never take the socket from a daemon that is still answering on it.
  if (int fd = connect_to(*addr); fd >= 0) {
    close(fd);
    return std::unexpected(std::format("ssg is already running; it listens on {}", path));
  }
  // What is left there is a stale socket from a daemon that stopped: remove
  // it. Anything else at the path is not ssg's to delete.
  struct stat st{};
  if (lstat(path.c_str(), &st) == 0) {
    if (!S_ISSOCK(st.st_mode)) {
      return std::unexpected(std::format("{} exists and is not a socket; ssg will not replace it", path));
    }
    unlink(path.c_str());
  }

  auto impl = std::make_unique<Impl>();
  impl->path = path;
  impl->on_request = std::move(on_request);
  impl->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (impl->listen_fd < 0) return std::unexpected("socket: " + errno_text());
  set_flags(impl->listen_fd);
  // Only this user may connect: the socket is created without group or other
  // permissions, and its directory is the user's own.
  mode_t old_mask = umask(0077);
  int bound = bind(impl->listen_fd, reinterpret_cast<const sockaddr*>(&*addr), sizeof *addr);
  umask(old_mask);
  if (bound != 0 || listen(impl->listen_fd, 64) != 0) {
    std::string err = std::format("cannot listen on {}: {}", path, errno_text());
    close(impl->listen_fd);
    return std::unexpected(err);
  }
  if (pipe(impl->wake) != 0) {
    close(impl->listen_fd);
    unlink(path.c_str());
    return std::unexpected("pipe: " + errno_text());
  }
  for (int fd : impl->wake) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  }

  impl->spare_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

  Impl* raw = impl.get();
  impl->thread = std::thread([raw] { raw->run(); });
  return std::unique_ptr<Server>(new Server(std::move(impl)));
}

Server::Server(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Server::~Server() {
  impl_->stopping.store(true);
  impl_->wake_up();
  impl_->thread.join();
  close(impl_->listen_fd);
  if (impl_->spare_fd >= 0) close(impl_->spare_fd);
  close(impl_->wake[0]);
  close(impl_->wake[1]);
  unlink(impl_->path.c_str());
}

void Server::send(std::uint64_t client, std::string line) {
  {
    std::lock_guard lock(impl_->mutex);
    impl_->outbox.emplace_back(client, std::move(line));
  }
  impl_->wake_up();
}

std::expected<Client, std::string> Client::connect(const std::string& path) {
  auto addr = address(path);
  if (!addr) return std::unexpected(addr.error());
  int fd = connect_to(*addr);
  if (fd < 0) {
    if (errno == ENOENT || errno == ECONNREFUSED) {
      return std::unexpected(std::format("ssg is not running (nothing listens on {})", path));
    }
    return std::unexpected(std::format("cannot connect to {}: {}", path, errno_text()));
  }
  fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  return Client(fd);
}

Client::Client(Client&& other) noexcept : fd_(std::exchange(other.fd_, -1)), buffer_(std::move(other.buffer_)) {}

Client& Client::operator=(Client&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) close(fd_);
    fd_ = std::exchange(other.fd_, -1);
    buffer_ = std::move(other.buffer_);
  }
  return *this;
}

Client::~Client() {
  if (fd_ >= 0) close(fd_);
}

std::expected<std::string, std::string> Client::call(std::string_view line, std::chrono::milliseconds timeout) {
  if (auto sent = send(line); !sent) return std::unexpected(sent.error());
  return receive(timeout);
}

std::expected<void, std::string> Client::send(std::string_view line) {
  std::string message(line);
  message += '\n';
  std::size_t sent = 0;
  while (sent < message.size()) {
    ssize_t n = ::send(fd_, message.data() + sent, message.size() - sent, kSendFlags);
    if (n < 0) {
      if (errno == EINTR) continue;
      return std::unexpected("cannot send: " + errno_text());
    }
    sent += static_cast<std::size_t>(n);
  }
  return {};
}

std::expected<std::string, std::string> Client::receive(std::chrono::milliseconds timeout) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    if (auto nl = buffer_.find('\n'); nl != std::string::npos) {
      std::string reply = buffer_.substr(0, nl);
      buffer_.erase(0, nl + 1);
      return reply;
    }
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) return std::unexpected(std::string("no reply from ssg in time"));
    pollfd pfd{fd_, POLLIN, 0};
    int ready = poll(&pfd, 1, static_cast<int>(left.count()));
    if (ready < 0 && errno == EINTR) continue;
    if (ready <= 0) continue;
    char buf[16384];
    ssize_t n = read(fd_, buf, sizeof buf);
    if (n == 0) return std::unexpected(std::string("ssg closed the connection"));
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      return std::unexpected("cannot read: " + errno_text());
    }
    buffer_.append(buf, static_cast<std::size_t>(n));
  }
}

}  // namespace ssg::ipc
