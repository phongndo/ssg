// ssg service: runs the daemon under launchd, so it starts at login, comes
// back if it crashes, and holds an Accessibility grant of its own rather than
// a terminal's.

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <print>
#include <thread>
#include <vector>

#include "cli/cli.hpp"
#include "config/config.hpp"
#include "core/text.hpp"

extern char** environ;  // NOLINT(readability-redundant-declaration): POSIX leaves it to the caller

namespace ssg::cli {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kLabel = "dev.ssg";

// `text` for a plist's <string>. XML has no way to write control characters
// or malformed UTF-8, so such a path has no plist.
std::expected<std::string, std::string> xml(std::string_view text) {
  if (!is_valid_utf8(text) || std::ranges::any_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; })) {
    return std::unexpected(std::string("a path launchd is given holds a control character or is not UTF-8"));
  }
  std::string out;
  for (char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      default: out += c;
    }
  }
  return out;
}

struct Paths {
  std::string program;  // this ssg, as launchd is to start it
  fs::path plist;
  fs::path log;
};

// This executable by the name it was started with. A package manager's link
// (/opt/homebrew/bin/ssg, ~/.nix-profile/bin/ssg) leads to the new version
// after an upgrade; the file it leads to today may be deleted by then.
std::expected<std::string, std::string> this_program() {
#ifdef __APPLE__
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string path(size, '\0');
  if (_NSGetExecutablePath(path.data(), &size) != 0) return std::unexpected(std::string("cannot find this executable"));
  path.resize(std::strlen(path.c_str()));
  std::error_code error;
  fs::path full = fs::absolute(path, error);
  if (error) return std::unexpected(std::format("cannot find this executable: {}", error.message()));
  return full.string();
#else
  return std::unexpected(std::string("ssg service needs macOS"));
#endif
}

std::expected<Paths, std::string> paths() {
  auto program = this_program();
  if (!program) return std::unexpected(program.error());
  const char* home = std::getenv("HOME");
  if (!home || !*home) return std::unexpected(std::string("HOME is not set"));
  fs::path library = fs::path(home) / "Library";
  return Paths{*program, library / "LaunchAgents" / std::format("{}.plist", kLabel), library / "Logs" / "ssg.log"};
}

struct Ran {
  bool ok = false;
  std::string output;  // stdout and stderr together
};

// Runs the program args[0], with nothing on its stdin to wait for.
Ran run(std::vector<std::string> args) {
  int ends[2];
  if (::pipe(ends) != 0) return {false, std::strerror(errno)};
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (auto& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);

  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addclose(&files, ends[0]);
  posix_spawn_file_actions_adddup2(&files, ends[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&files, ends[1], STDERR_FILENO);
  posix_spawn_file_actions_addclose(&files, ends[1]);
  pid_t pid = 0;
  int failed = ::posix_spawn(&pid, argv[0], &files, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&files);
  ::close(ends[1]);

  Ran ran;
  char buffer[4096];
  for (ssize_t n = 0; failed == 0;) {
    n = ::read(ends[0], buffer, sizeof buffer);
    if (n > 0) ran.output.append(buffer, static_cast<std::size_t>(n));
    if (n == 0 || (n < 0 && errno != EINTR)) break;
  }
  ::close(ends[0]);
  if (failed != 0) return {false, std::strerror(failed)};
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  while (ran.output.ends_with('\n')) ran.output.pop_back();
  ran.ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
  return ran;
}

Ran launchctl(std::vector<std::string> args) {
  args.insert(args.begin(), "/bin/launchctl");
  return run(std::move(args));
}

std::string domain() {
  return std::format("gui/{}", ::getuid());
}
std::string job() {
  return std::format("{}/{}", domain(), kLabel);
}
bool loaded() {
  return launchctl({"print", job()}).ok;
}

// Asks the daemon for `method`'s result. A daemon that hangs counts as one that
// does not answer: restarting it is what these commands are for.
std::optional<std::string> ask(std::string_view method) {
  auto client = ipc::Client::connect(ipc::default_socket_path());
  if (!client) return std::nullopt;
  auto line = client->call(proto::request_line(1, method, "{}"), 2s);
  auto reply = line ? proto::parse_reply(*line) : std::unexpected(line.error());
  if (!reply || !reply->ok) return std::nullopt;
  return reply->result;
}
bool answers() {
  return ask("ping").has_value();
}

// Polls `done` until it holds or `limit` passes: launchctl returns before a
// job has finished starting or stopping, and offers nothing to wait on.
template <class F>
bool wait_for(F done, std::chrono::milliseconds limit) {
  auto until = std::chrono::steady_clock::now() + limit;
  while (!done()) {
    if (std::chrono::steady_clock::now() >= until) return false;
    std::this_thread::sleep_for(50ms);
  }
  return true;
}

int fail(std::string_view why) {
  std::println(stderr, "ssg service: {}", why);
  return kFailed;
}

// Writes `text` beside `path` and renames it over, so a reader sees the old
// file or the new one, never part of either.
std::expected<void, std::string> replace_file(const fs::path& path, const std::string& text) {
  std::error_code error;
  fs::create_directories(path.parent_path(), error);
  if (error) return std::unexpected(std::format("cannot create {}: {}", path.parent_path().string(), error.message()));
  fs::path next = path;
  next += ".new";
  std::FILE* file = std::fopen(next.c_str(), "we");
  bool written = file && std::fwrite(text.data(), 1, text.size(), file) == text.size();
  if (file && std::fclose(file) != 0) written = false;
  if (!written || std::rename(next.c_str(), path.c_str()) != 0) {
    std::string why = std::strerror(errno);
    ::unlink(next.c_str());
    return std::unexpected(std::format("cannot write {}: {}", path.string(), why));
  }
  return {};
}

// Writes the starter config if nothing is at `path`; a config already there,
// or a link to one, is never touched.
std::expected<void, std::string> ensure_config(const fs::path& path) {
  struct stat st{};
  if (::lstat(path.c_str(), &st) == 0) return {};
  if (auto wrote = replace_file(path, std::string(config::kStarterConfig)); !wrote) return wrote;
  std::println(
      "wrote a starter config to {}\nIt binds Option with letters and punctuation, so edit it if you type "
      "characters that way",
      path.string());
  return {};
}

// A daemon whose config does not load runs without keys, so find out first.
std::expected<void, std::string> config_loads(const std::string& path) {
  config::Runtime lua;
  if (auto config = lua.load(path); !config) {
    return std::unexpected(std::format("{} does not load: {}", path, config.error()));
  }
  return {};
}

// Waits for the daemon to settle, prints its doctor, and asks for what it
// lacks. launchd holds back a job that ran for less than the plist's
// ThrottleInterval, so a quick restart takes that long.
int report(const Paths& p, bool prompt) {
  std::optional<std::string> raw;
  glz::generic v;
  wait_for(
      [&] {
        raw = ask("doctor");
        if (raw && glz::read_json(v, *raw)) raw.reset();
        // The daemon answers before its config has loaded.
        return raw && (v["config"]["loaded"].get<bool>() || !text(v["config"], "error").empty());
      },
      10s);
  if (!raw) return fail(std::format("ssg does not answer; `ssg service log` shows {}", p.log.string()));
  print_result("doctor", *raw);
  if (prompt && !v["caps"]["accessibility"].get<bool>()) {
    std::println("\nTurn on ssg in the System Settings window that opens. The keys work as soon as you do.");
    run({"/usr/bin/open", "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"});
  }
  return kOk;
}

int start(const Paths& p, std::span<char*> args) {
  auto options = daemon_options("service start", args);
  if (!options) return options.error();
  // launchd starts the daemon in /, so a relative path must not reach it.
  std::error_code error;
  options->config_path = fs::absolute(options->config_path, error).string();
  if (!options->record_path.empty()) options->record_path = fs::absolute(options->record_path, error).string();

  if (auto ready = ensure_config(options->config_path); !ready) return fail(ready.error());
  if (auto loads = config_loads(options->config_path); !loads) return fail(loads.error());
  auto plist = service_plist(p.program, *options, p.log.string());
  if (!plist) return fail(plist.error());

  bool running = loaded();
  if (!running && answers()) return fail("ssg already runs outside launchd (`ssg daemon`); stop that one first");
  fs::create_directories(p.log.parent_path(), error);
  if (auto wrote = replace_file(p.plist, *plist); !wrote) return fail(wrote.error());
  // launchd reads a plist only when it loads the job, so a running one is
  // loaded afresh.
  if (running) {
    launchctl({"bootout", job()});
    if (!wait_for([] { return !loaded(); }, 5s)) return fail("the running ssg did not stop");
  }
  // launchd can refuse for a moment after a bootout, while the old job goes.
  Ran ran;
  if (!wait_for([&] { return (ran = launchctl({"bootstrap", domain(), p.plist.string()})).ok; }, 2s)) {
    return fail(std::format("launchd would not start ssg: {}", ran.output));
  }
  return report(p, options->prompt);
}

int stop(const Paths& p) {
  if (loaded()) {
    auto ran = launchctl({"bootout", job()});
    if (!wait_for([] { return !loaded(); }, 5s)) return fail(std::format("ssg did not stop: {}", ran.output));
  }
  std::error_code error;
  fs::remove(p.plist, error);
  if (error) return fail(std::format("cannot remove {}: {}", p.plist.string(), error.message()));
  std::println("ssg is stopped and will not start at login");
  return kOk;
}

// Restarts the job with the options it has: launchd follows the program's
// path again, so this moves the daemon to a version just installed.
int restart(const Paths& p) {
  if (!loaded()) return fail("ssg is not running; `ssg service start` starts it");
  // The config the daemon runs, which --config may have chosen.
  auto raw = ask("doctor");
  if (glz::generic v; raw && !glz::read_json(v, *raw)) {
    if (auto loads = config_loads(text(v["config"], "path")); !loads) {
      return fail(std::format("{}\nFix it, then run this again; the running ssg is unchanged", loads.error()));
    }
  }
  if (auto ran = launchctl({"kickstart", "-k", job()}); !ran.ok) return fail(ran.output);
  return report(p, true);
}

int status(const Paths& p) {
  if (!loaded()) {
    std::println("{}", answers() ? "ssg runs, but not under launchd" : "ssg is off; `ssg service start` starts it");
    return kNotRunning;
  }
  return report(p, false);
}

int follow_log(const Paths& p) {
  ::execl("/usr/bin/tail", "tail", "-n", "40", "-F", p.log.c_str(), static_cast<char*>(nullptr));
  return fail(std::format("cannot run tail: {}", std::strerror(errno)));
}

}  // namespace

std::expected<std::string, std::string> service_plist(const std::string& program, const DaemonOptions& options,
                                                      const std::string& log) {
  // The config is named even when it is the default: launchd does not have
  // the XDG_CONFIG_HOME or SSG_CONFIG that chose it here.
  std::vector<std::string> args{program, "daemon", "--config", options.config_path};
  if (!options.prompt) args.emplace_back("--no-prompt");
  if (options.listen_only) args.emplace_back("--listen-only");
  if (!options.record_path.empty()) args.insert(args.end(), {"--record", options.record_path});
  std::string arguments;
  for (const auto& arg : args) {
    auto escaped = xml(arg);
    if (!escaped) return std::unexpected(escaped.error());
    arguments += std::format("    <string>{}</string>\n", *escaped);
  }
  auto socket = xml(options.socket_path);
  auto out = xml(log);
  if (!socket) return std::unexpected(socket.error());
  if (!out) return std::unexpected(out.error());
  return std::format(R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>{}</string>
  <key>ProgramArguments</key>
  <array>
{}  </array>
  <key>EnvironmentVariables</key>
  <dict><key>SSG_SOCKET</key><string>{}</string></dict>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>ProcessType</key><string>Interactive</string>
  <key>ThrottleInterval</key><integer>5</integer>
  <key>StandardOutPath</key><string>{}</string>
  <key>StandardErrorPath</key><string>{}</string>
</dict>
</plist>
)",
                     kLabel, arguments, *socket, *out, *out);
}

int run_service(std::span<char*> args) {
  std::string_view action = args.empty() ? std::string_view() : args[0];
  auto rest = args.empty() ? args : args.subspan(1);
  bool known = action == "start" || action == "stop" || action == "restart" || action == "status" || action == "log";
  if (!known || (action != "start" && !rest.empty())) {
    std::println(stderr, "usage: ssg service start [--config PATH] [--no-prompt] [--listen-only] [--record FILE]");
    std::println(stderr, "       ssg service stop | restart | status | log");
    return kUsage;
  }
  auto p = paths();
  if (!p) return fail(p.error());
  if (action == "start") return start(*p, rest);
  if (action == "stop") return stop(*p);
  if (action == "restart") return restart(*p);
  if (action == "status") return status(*p);
  return follow_log(*p);
}

}  // namespace ssg::cli
