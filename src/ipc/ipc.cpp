#include "ipc/ipc.hpp"

#include <fcntl.h>
#include <poll.h>
#ifdef __APPLE__
#include <sys/event.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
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
constexpr std::size_t kMaxTotalBacklog = 32 << 20;
constexpr std::size_t kKeepCapacity = 64 << 10;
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

void tune_buffers(int fd) {
  int sz = 65536;
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
}

void set_flags(int fd) {
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  tune_buffers(fd);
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
  // Server-thread-only read state.
  struct ConnRead {
    int fd = -1;
    std::string in;
    std::size_t in_pos = 0;

    std::size_t in_size() const noexcept { return in.size() - in_pos; }
  };

  // Mutex-protected write state. Removing an entry from write_conns happens
  // under `mutex` BEFORE the server thread closes its fd, so any thread holding
  // `mutex` that finds an entry is guaranteed its fd is still open and valid.
  struct ConnWrite {
    int fd = -1;
    std::string out;
    std::size_t out_pos = 0;
    bool write_armed = false;
    bool drop_requested = false;
    std::shared_ptr<const void> lifetime = {};

    std::size_t out_size() const noexcept { return out.size() - out_pos; }
  };

  std::string path;
  OnRequest on_request;
  int listen_fd = -1;
  int spare_fd = -1;
#ifdef __APPLE__
  int kq = -1;
  static constexpr std::uintptr_t kWakeIdent = 1;
#else
  int wake_pipe[2] = {-1, -1};
#endif
  std::thread thread;
  std::atomic<bool> stopping{false};

  std::mutex mutex;  // guards write_conns, pending_ops, wake_pending
  std::unordered_map<std::uint64_t, ConnWrite> write_conns;
  std::size_t backlog = 0;  // sum of out_size() across write_conns, under mutex
  std::vector<std::uint64_t> pending_ops;
  bool wake_pending = false;

  // Owned exclusively by the server thread.
  std::vector<std::uint64_t> ops_scratch;
  std::unordered_map<std::uint64_t, ConnRead> read_conns;
  std::uint64_t next_client = 1;

  void discard_locked(ConnWrite& cw) {
    backlog -= cw.out_size();
    cw.drop_requested = true;
    cw.lifetime.reset();
    std::string{}.swap(cw.out);
    cw.out_pos = 0;
  }

  bool enqueue_locked(ConnWrite& cw, std::string_view data, bool& wake) {
    if (data.size() > kMaxBacklog - cw.out_size()) {
      discard_locked(cw);
      return false;
    }
    // Global pressure belongs to the largest existing backlog, which
    // may be a different connection from the one needing space now.
    while (data.size() > kMaxTotalBacklog - backlog) {
      auto largest = std::ranges::max_element(write_conns, {}, [](const auto& item) { return item.second.out_size(); });
      discard_locked(largest->second);
      if (&largest->second == &cw) return false;
      // send_from_server only handles its own descriptor inline. Schedule
      // the other descriptor for removal even when we're on that thread.
      wake |= queue_op_locked(largest->first);
    }
    cw.out.append(data);
    backlog += data.size();
    return true;
  }

#ifdef __APPLE__
  // Called ONLY on the server thread with `mutex` held. Returns false if
  // registering write readiness fails permanently so the caller drops it
  // instead of leaving queued replies stranded.
  bool arm_write_locked(std::uint64_t id, ConnWrite& cw) {
    if (cw.write_armed) return true;
    struct kevent ev{};
    EV_SET(&ev, cw.fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0,
           reinterpret_cast<void*>(static_cast<std::uintptr_t>(id)));
    while (kevent(kq, &ev, 1, nullptr, 0, nullptr) != 0) {
      if (errno == EINTR) continue;
      discard_locked(cw);
      return false;
    }
    cw.write_armed = true;
    return true;
  }

  void run() {
    struct kevent events[64];
    while (!stopping.load(std::memory_order_acquire)) {
      int n = kevent(kq, nullptr, 0, events, 64, nullptr);
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      bool woke = false;
      for (int i = 0; i < n; ++i) {
        const struct kevent& ev = events[i];
        if (ev.filter == EVFILT_USER) {
          woke = true;
        } else if (ev.filter == EVFILT_READ && static_cast<int>(ev.ident) == listen_fd) {
          accept_all();
        } else if (ev.filter == EVFILT_READ) {
          auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ev.udata));
          read_from(id);
        } else if (ev.filter == EVFILT_WRITE) {
          auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ev.udata));
          handle_writable(id);
        }
      }
      if (woke) process_pending_ops();
    }
    close_all();
  }
#else
  bool arm_write_locked(std::uint64_t, ConnWrite&) { return true; }

  void run() {
    std::vector<pollfd> fds;
    std::vector<std::uint64_t> ids;
    while (!stopping.load(std::memory_order_acquire)) {
      fds.clear();
      ids.clear();
      fds.push_back({wake_pipe[0], POLLIN, 0});
      fds.push_back({listen_fd, POLLIN, 0});
      {
        std::lock_guard lock(mutex);
        for (auto& [id, cr] : read_conns) {
          short events = POLLIN;
          if (auto wit = write_conns.find(id); wit != write_conns.end() && wit->second.out_size() > 0) {
            events |= POLLOUT;
          }
          fds.push_back({cr.fd, events, 0});
          ids.push_back(id);
        }
      }
      if (poll(fds.data(), static_cast<nfds_t>(fds.size()), -1) < 0) {
        if (errno == EINTR) continue;
        break;
      }

      if (fds[0].revents & POLLIN) {
        char drain[64];
        while (read(wake_pipe[0], drain, sizeof drain) > 0) {
        }
        process_pending_ops();
      }
      if (fds[1].revents & POLLIN) accept_all();
      for (std::size_t i = 2; i < fds.size(); ++i) {
        std::uint64_t id = ids[i - 2];
        short revents = fds[i].revents;
        if (revents & (POLLIN | POLLHUP | POLLERR)) {
          if (!read_from(id)) continue;
        }
        if (revents & POLLOUT) handle_writable(id);
      }
    }
    close_all();
  }
#endif

  void close_all() {
    {
      std::lock_guard lock(mutex);
      write_conns.clear();
      backlog = 0;
      pending_ops.clear();
    }
    for (auto& [id, cr] : read_conns) close(cr.fd);
    read_conns.clear();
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
      if (peer_uid(fd) != geteuid() || read_conns.size() >= kMaxClients) {
        close(fd);
        continue;
      }
      set_flags(fd);
      std::uint64_t id = next_client++;
#ifdef __APPLE__
      struct kevent ev{};
      EV_SET(&ev, fd, EVFILT_READ, EV_ADD, 0, 0, reinterpret_cast<void*>(static_cast<std::uintptr_t>(id)));
      if (kevent(kq, &ev, 1, nullptr, 0, nullptr) != 0) {
        close(fd);
        continue;
      }
#endif
      {
        std::lock_guard lock(mutex);
        write_conns.emplace(id, ConnWrite{fd, {}, 0, false, false});
      }
      read_conns.emplace(id, ConnRead{fd, {}, 0});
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

  // Called ONLY on the server thread without holding `mutex`.
  void drop(std::uint64_t id) {
    int fd = -1;
    {
      std::lock_guard lock(mutex);
      if (auto wit = write_conns.find(id); wit != write_conns.end()) {
        fd = wit->second.fd;
        backlog -= wit->second.out_size();
        write_conns.erase(wit);
      }
    }
    if (auto rit = read_conns.find(id); rit != read_conns.end()) {
      if (fd < 0) fd = rit->second.fd;
      read_conns.erase(rit);
    }
    if (fd >= 0) close(fd);
  }

  // Called with the mutex held for any descriptor that needs follow-up
  // outside the current call. Returns true if the server needs waking.
  bool queue_op_locked(std::uint64_t id) {
    pending_ops.push_back(id);
    if (!wake_pending) {
      wake_pending = true;
      return true;
    }
    return false;
  }

  // Called with `mutex` held. Flushes queued bytes in cw.out non-blockingly.
  // Returns false if the connection hit a hard error or backlog overflow.
  bool flush_locked(ConnWrite& cw) {
    while (cw.out_pos < cw.out.size()) {
      ssize_t n = ::send(cw.fd, cw.out.data() + cw.out_pos, cw.out.size() - cw.out_pos, kSendFlags);
      if (n > 0) {
        cw.out_pos += static_cast<std::size_t>(n);
        backlog -= static_cast<std::size_t>(n);
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
      discard_locked(cw);
      return false;
    }
    if (cw.out_pos == cw.out.size()) {
      if (cw.out.capacity() > kKeepCapacity)
        std::string{}.swap(cw.out);
      else
        cw.out.clear();
      cw.out_pos = 0;
      return true;
    }
    if (cw.out_pos >= 8192) {
      cw.out.erase(0, cw.out_pos);
      cw.out_pos = 0;
    }
    return true;
  }

  // Called with `mutex` held. `data` already includes its trailing '\n'.
  // Writes directly without waking the server thread whenever the socket buffer
  // accepts the full message; falls back to queuing + waking the server thread
  // only on partial write, EAGAIN, or hard error.
  bool write_raw_locked(std::uint64_t id, ConnWrite& cw, std::string_view data, bool from_server_thread) {
    if (cw.drop_requested) return false;
    const bool idle = cw.out_size() == 0;
    if (idle) {
      std::size_t off = 0;
      while (off < data.size()) {
        ssize_t n = ::send(cw.fd, data.data() + off, data.size() - off, kSendFlags);
        if (n > 0) {
          off += static_cast<std::size_t>(n);
          continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
        discard_locked(cw);
        return !from_server_thread && queue_op_locked(id);
      }
      if (off == data.size()) return false;
      data.remove_prefix(off);
    }
    bool wake = false;
    bool queued = enqueue_locked(cw, data, wake);
    if (!from_server_thread && (!queued || (idle && !cw.write_armed))) wake |= queue_op_locked(id);
    return wake;
  }

  // Sends an error reply from the server thread itself (during read_from).
  bool send_from_server(std::uint64_t id, std::string line) {
    line.push_back('\n');
    bool should_drop = false;
    bool wake = false;
    {
      std::lock_guard lock(mutex);
      auto wit = write_conns.find(id);
      if (wit == write_conns.end()) return false;
      wake = write_raw_locked(id, wit->second, line, /*from_server_thread=*/true);
      if (wit->second.drop_requested) {
        should_drop = true;
      } else if (wit->second.out_size() > 0 && !wit->second.write_armed) {
        if (!arm_write_locked(id, wit->second)) should_drop = true;
      }
    }
    if (wake) wake_up();
    if (should_drop) {
      drop(id);
      return false;
    }
    return true;
  }

  void handle_writable(std::uint64_t id) {
    bool should_drop = false;
    {
      std::lock_guard lock(mutex);
      auto wit = write_conns.find(id);
      if (wit == write_conns.end()) return;
      wit->second.write_armed = false;
      if (wit->second.drop_requested || !flush_locked(wit->second)) {
        should_drop = true;
      } else if (wit->second.out_size() > 0) {
        if (!arm_write_locked(id, wit->second)) should_drop = true;
      }
    }
    if (should_drop) drop(id);
  }

  void process_pending_ops() {
    ops_scratch.clear();
    {
      std::lock_guard lock(mutex);
      ops_scratch.swap(pending_ops);
      wake_pending = false;
    }
    for (std::uint64_t id : ops_scratch) {
      bool should_drop = false;
      {
        std::lock_guard lock(mutex);
        auto wit = write_conns.find(id);
        if (wit == write_conns.end()) continue;
        if (wit->second.drop_requested) {
          should_drop = true;
        } else if (wit->second.out_size() > 0) {
          if (!flush_locked(wit->second)) {
            should_drop = true;
          } else if (wit->second.out_size() > 0 && !wit->second.write_armed) {
            if (!arm_write_locked(id, wit->second)) should_drop = true;
          }
        }
      }
      if (should_drop) drop(id);
    }
  }

  // Handles one complete line (without trailing '\n'). Returns false if dropped.
  bool dispatch_line(std::uint64_t id, std::string_view line) {
    if (line.empty() || line == "\r") return true;
    auto request = proto::parse_request(line);
    if (request) {
      on_request(id, std::move(*request));
      return true;
    }
    return send_from_server(id, proto::error_line(request.error().id, request.error().code, request.error().message));
  }

  // Reads what the client sent and handles each complete line. Returns false
  // if the client was dropped.
  bool read_from(std::uint64_t id) {
    auto found = read_conns.find(id);
    if (found == read_conns.end()) return false;  // dropped earlier in this pass
    ConnRead& conn = found->second;
    // The previous pass consumed all complete lines. Search only new bytes.
    const std::size_t checked = conn.in.size();
    char buf[16384];

    // Fast path: empty carry-over buffer and a single non-full read (the 99% case)
    // parses lines directly out of stack `buf` with zero heap copy into conn.in.
    if (conn.in.empty()) {
      ssize_t n = read(conn.fd, buf, sizeof buf);
      if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        drop(id);
        return false;
      }
      if (n <= 0) return true;
      auto len = static_cast<std::size_t>(n);
      if (len < sizeof buf) {
        std::size_t start = 0;
        while (start < len) {
          const void* found_nl = std::memchr(buf + start, '\n', len - start);
          if (!found_nl) break;
          auto nl = static_cast<std::size_t>(static_cast<const char*>(found_nl) - buf);
          if (!dispatch_line(id, std::string_view(buf + start, nl - start))) return false;
          start = nl + 1;
        }
        if (start < len) {
          auto it = read_conns.find(id);
          if (it == read_conns.end()) return false;
          it->second.in.assign(buf + start, len - start);
        }
        return true;
      }
      conn.in.append(buf, len);
    }

    // Read at most a line's worth per pass, so a client that keeps writing
    // cannot grow its buffer without bound or hold up the others; poll/kqueue
    // reports the rest next pass.
    std::size_t budget = kMaxLine + sizeof buf;
    while (budget > 0) {
      ssize_t n = read(conn.fd, buf, sizeof buf);
      if (n > 0) {
        conn.in.append(buf, static_cast<std::size_t>(n));
        budget -= std::min(budget, static_cast<std::size_t>(n));
        if (static_cast<std::size_t>(n) < sizeof buf) break;
        continue;
      }
      if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        drop(id);
        return false;
      }
      break;
    }

    std::size_t start = conn.in_pos;
    for (std::size_t nl; (nl = conn.in.find('\n', std::max(start, checked))) != std::string::npos; start = nl + 1) {
      std::string_view line(conn.in.data() + start, nl - start);
      if (!dispatch_line(id, line)) return false;
      // Re-validate iterator in case dispatch_line dropped the connection.
      auto it = read_conns.find(id);
      if (it == read_conns.end()) return false;
    }
    conn.in_pos = start;
    if (conn.in_pos == conn.in.size()) {
      conn.in.clear();
      conn.in_pos = 0;
    } else if (conn.in_pos >= 8192) {
      conn.in.erase(0, conn.in_pos);
      conn.in_pos = 0;
    }
    if (conn.in_size() > kMaxLine) {
      drop(id);
      return false;
    }
    return true;
  }

  void wake_up() {
#ifdef __APPLE__
    struct kevent ev{};
    EV_SET(&ev, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    (void)kevent(kq, &ev, 1, nullptr, 0, nullptr);
#else
    char byte = 1;
    (void)!write(wake_pipe[1], &byte, 1);
#endif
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
    if (bound == 0) unlink(path.c_str());
    return std::unexpected(err);
  }
#ifdef __APPLE__
  impl->kq = kqueue();
  if (impl->kq < 0) {
    std::string err = "kqueue: " + errno_text();
    close(impl->listen_fd);
    unlink(path.c_str());
    return std::unexpected(err);
  }
  fcntl(impl->kq, F_SETFD, FD_CLOEXEC);
  struct kevent reg[2]{};
  EV_SET(&reg[0], Impl::kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
  EV_SET(&reg[1], impl->listen_fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
  if (kevent(impl->kq, reg, 2, nullptr, 0, nullptr) != 0) {
    std::string err = "kevent: " + errno_text();
    close(impl->kq);
    close(impl->listen_fd);
    unlink(path.c_str());
    return std::unexpected(err);
  }
#else
  if (pipe(impl->wake_pipe) != 0) {
    close(impl->listen_fd);
    unlink(path.c_str());
    return std::unexpected("pipe: " + errno_text());
  }
  for (int fd : impl->wake_pipe) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  }
#endif

  impl->spare_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

  Impl* raw = impl.get();
  impl->thread = std::thread([raw] { raw->run(); });
  return std::unique_ptr<Server>(new Server(std::move(impl)));
}

Server::Server(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Server::~Server() {
  impl_->stopping.store(true, std::memory_order_release);
  impl_->wake_up();
  impl_->thread.join();
  close(impl_->listen_fd);
  if (impl_->spare_fd >= 0) close(impl_->spare_fd);
#ifdef __APPLE__
  close(impl_->kq);
#else
  close(impl_->wake_pipe[0]);
  close(impl_->wake_pipe[1]);
#endif
  unlink(impl_->path.c_str());
}

void Server::send(std::uint64_t client, std::string line) {
  line.push_back('\n');
  bool need_wake = false;
  {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->write_conns.find(client);
    if (it == impl_->write_conns.end()) return;
    need_wake = impl_->write_raw_locked(client, it->second, line, /*from_server_thread=*/false);
  }
  if (need_wake) impl_->wake_up();
}

std::weak_ptr<const void> Server::lifetime(std::uint64_t client) {
  std::lock_guard lock(impl_->mutex);
  auto it = impl_->write_conns.find(client);
  if (it == impl_->write_conns.end() || it->second.drop_requested) return {};
  auto& token = it->second.lifetime;
  if (!token) token = std::make_shared<char>();
  return token;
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
  tune_buffers(fd);
  return Client(fd);
}

Client::Client(Client&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      buffer_(std::move(other.buffer_)),
      read_pos_(std::exchange(other.read_pos_, 0)),
      scan_pos_(std::exchange(other.scan_pos_, 0)),
      rcv_timeout_(std::exchange(other.rcv_timeout_, std::chrono::milliseconds(-1))) {}

Client& Client::operator=(Client&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) close(fd_);
    fd_ = std::exchange(other.fd_, -1);
    buffer_ = std::move(other.buffer_);
    read_pos_ = std::exchange(other.read_pos_, 0);
    scan_pos_ = std::exchange(other.scan_pos_, 0);
    rcv_timeout_ = std::exchange(other.rcv_timeout_, std::chrono::milliseconds(-1));
  }
  return *this;
}

Client::~Client() {
  if (fd_ >= 0) close(fd_);
}

void Client::interrupt() const noexcept {
  (void)shutdown(fd_, SHUT_RDWR);
}

std::expected<std::string, std::string> Client::call(std::string_view line, std::chrono::milliseconds timeout) {
  if (auto sent = send(line); !sent) return std::unexpected(sent.error());
  return receive(timeout);
}

std::expected<void, std::string> Client::send(std::string_view line) {
  const std::size_t total = line.size() + 1;
  if (total <= 4096) {
    char buf[4096];
    std::memcpy(buf, line.data(), line.size());
    buf[line.size()] = '\n';
    std::size_t sent = 0;
    while (sent < total) {
      ssize_t n = ::send(fd_, buf + sent, total - sent, kSendFlags);
      if (n < 0) {
        if (errno == EINTR) continue;
        return std::unexpected("cannot send: " + errno_text());
      }
      sent += static_cast<std::size_t>(n);
    }
    return {};
  }
  char nl = '\n';
  std::size_t sent = 0;
  while (sent < total) {
    iovec iov[2];
    int iovcnt = 0;
    if (sent < line.size()) {
      iov[iovcnt++] = {const_cast<char*>(line.data() + sent), line.size() - sent};
      iov[iovcnt++] = {&nl, 1};
    } else {
      iov[iovcnt++] = {&nl, 1};
    }
    msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = iovcnt;
    ssize_t n = ::sendmsg(fd_, &msg, kSendFlags);
    if (n < 0) {
      if (errno == EINTR) continue;
      return std::unexpected("cannot send: " + errno_text());
    }
    sent += static_cast<std::size_t>(n);
  }
  return {};
}

std::expected<std::string, std::string> Client::receive(std::chrono::milliseconds timeout) {
  char buf[32768];
  auto take_line = [&]() -> std::optional<std::string> {
    if (auto nl = buffer_.find('\n', scan_pos_); nl != std::string::npos) {
      if (read_pos_ == 0 && nl >= sizeof buf) {
        // Give the caller the large allocation. Retain only the pipelined tail.
        std::string reply = std::move(buffer_);
        buffer_.assign(reply, nl + 1, std::string::npos);
        reply.resize(nl);
        scan_pos_ = 0;
        return reply;
      }
      std::string reply(buffer_.data() + read_pos_, nl - read_pos_);
      read_pos_ = nl + 1;
      if (read_pos_ == buffer_.size()) {
        buffer_.clear();
        read_pos_ = 0;
      } else if (read_pos_ >= 8192) {
        buffer_.erase(0, read_pos_);
        read_pos_ = 0;
      }
      scan_pos_ = read_pos_;
      return reply;
    }
    // A partial reply following another line can grow large. Drop the
    // consumed prefix now so the next complete reply can move out intact.
    if (read_pos_ != 0) {
      buffer_.erase(0, read_pos_);
      read_pos_ = 0;
    }
    scan_pos_ = buffer_.size();
    return std::nullopt;
  };

  if (auto line = take_line()) return std::move(*line);

  if (timeout.count() <= 0) {
    ssize_t n = ::recv(fd_, buf, sizeof buf, MSG_DONTWAIT);
    if (n > 0) {
      buffer_.append(buf, static_cast<std::size_t>(n));
      if (auto line = take_line()) return std::move(*line);
      return std::unexpected(std::string(kTimeout));
    }
    if (n == 0) return std::unexpected(std::string("ssg closed the connection"));
    if (errno == EAGAIN || errno == EWOULDBLOCK) return std::unexpected(std::string(kTimeout));
    return std::unexpected("cannot read: " + errno_text());
  }

  // One shared deadline covers both the fast blocking read and any follow-up
  // poll iterations if the first read returns a partial line or EINTR.
  const auto deadline = std::chrono::steady_clock::now() + timeout;

  // Fast path: cache SO_RCVTIMEO on the socket so a normal synchronous reply
  // completes in ONE blocking read() syscall (no poll).
  bool have_sock_timeout = (rcv_timeout_ == timeout);
  if (!have_sock_timeout) {
    auto clamped = std::min(timeout, std::chrono::milliseconds(86'400'000));
    timeval tv{};
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(clamped.count() / 1000);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>((clamped.count() % 1000) * 1000);
    if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0) {
      rcv_timeout_ = timeout;
      have_sock_timeout = true;
    }
  }

  if (have_sock_timeout) {
    ssize_t n = read(fd_, buf, sizeof buf);
    if (n > 0) {
      auto len = static_cast<std::size_t>(n);
      if (buffer_.empty()) {
        if (const void* found_nl = std::memchr(buf, '\n', len)) {
          auto nl = static_cast<std::size_t>(static_cast<const char*>(found_nl) - buf);
          std::string reply(buf, nl);
          if (nl + 1 < len) buffer_.assign(buf + nl + 1, len - nl - 1);
          return reply;
        }
        scan_pos_ = len;
      }
      buffer_.append(buf, len);
    } else if (n == 0) {
      return std::unexpected(std::string("ssg closed the connection"));
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return std::unexpected(std::string(kTimeout));
      }
    } else if (errno != EINTR) {
      return std::unexpected("cannot read: " + errno_text());
    }
  }

  // Slow path: partial multi-chunk reply, EINTR, or setsockopt unsupported.
  while (true) {
    if (auto line = take_line()) return std::move(*line);
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) return std::unexpected(std::string(kTimeout));
    pollfd pfd{fd_, POLLIN, 0};
    int ready = poll(&pfd, 1, static_cast<int>(left.count()));
    if (ready < 0 && errno == EINTR) continue;
    if (ready <= 0) continue;
    ssize_t n = read(fd_, buf, sizeof buf);
    if (n == 0) return std::unexpected(std::string("ssg closed the connection"));
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return std::unexpected("cannot read: " + errno_text());
    }
    buffer_.append(buf, static_cast<std::size_t>(n));
  }
}

}  // namespace ssg::ipc
