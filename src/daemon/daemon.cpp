// The daemon: one main thread that owns the state, feeds events to the
// reducer, and performs the effects it returns. The config's Lua lives on its
// own serial queue, so a slow config or key function never delays a key.

#include "daemon/daemon.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <format>
#include <memory>
#include <vector>

#include "config/config.hpp"
#include "core/reduce.hpp"
#include "ipc/ipc.hpp"
#include "platform/mac.hpp"

namespace ssg {
namespace {

class Daemon {
 public:
  explicit Daemon(const DaemonOptions& options)
      : options_(options),
        lua_queue_(dispatch_queue_create("dev.ssg.lua", DISPATCH_QUEUE_SERIAL)),
        lua_(std::make_unique<config::Runtime>()) {}

  ~Daemon() { dispatch_release(lua_queue_); }

  int run() {
    post_ = [this](Event event) { platform::on_main([this, e = std::move(event)] { dispatch(e); }); };

    auto server = ipc::Server::start(options_.socket_path, [this](std::uint64_t client, proto::Request request) {
      Time at = platform::now();
      platform::on_main([this, client, at, r = std::move(request)] {
        // Doctor answers with what is true now, not at start-up.
        if (std::holds_alternative<Doctor>(r.command)) dispatch(CapabilitiesChanged{capabilities(false), at});
        dispatch(RequestReceived{{client, r.id}, r.command, at});
      });
    });
    if (!server) {
      platform::log(Log::Level::Error, server.error());
      return 1;
    }
    server_ = std::move(*server);

    Capabilities caps = capabilities(options_.prompt);
    if (auto tap = platform::HotkeyTap::start(options_.listen_only, post_)) {
      tap_ = std::move(*tap);
    } else {
      platform::log(Log::Level::Error, tap.error());
      watch_for_accessibility();
    }
    caps.event_tap = tap_ != nullptr;
    workspace_ = platform::Workspace::start(post_);
    windows_ = platform::Windows::start(post_);

    platform::log(Log::Level::Info,
                  std::format("ssg {} listening on {}{}", kVersion, options_.socket_path,
                              options_.listen_only ? " (listen only: keys are reported, never swallowed)" : ""));
    dispatch(Started{workspace_->running_apps(), workspace_->front(), caps, options_.config_path, platform::now()});

    for (int sig : {SIGINT, SIGTERM}) {
      std::signal(sig, SIG_IGN);
      dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, static_cast<uintptr_t>(sig), 0,
                                                        dispatch_get_main_queue());
      dispatch_source_set_event_handler_f(source, [](void*) { CFRunLoopStop(CFRunLoopGetMain()); });
      dispatch_resume(source);
      signal_sources_.push_back(source);
    }
    CFRunLoopRun();

    for (dispatch_source_t source : signal_sources_) {
      dispatch_source_cancel(source);
      dispatch_release(source);
    }
    signal_sources_.clear();
    CFNotificationCenterRemoveEveryObserver(CFNotificationCenterGetDistributedCenter(), this);
    // Let Lua finish what it is running, then close it on its own queue.
    dispatch_sync_f(lua_queue_, this, [](void* self) { static_cast<Daemon*>(self)->lua_.reset(); });
    platform::log(Log::Level::Info, "ssg stopped");
    tap_.reset();
    server_.reset();  // removes the socket
    windows_.reset();
    workspace_.reset();
    return 0;
  }

 private:
  // macOS posts com.apple.accessibility.api when any app's Accessibility grant
  // changes. Until ssg's arrives there is no tap; then ssg starts one, so
  // granting access in System Settings turns hotkeys on without a restart.
  void watch_for_accessibility() {
    CFNotificationCenterAddObserver(
        CFNotificationCenterGetDistributedCenter(), this,
        [](CFNotificationCenterRef, void* observer, CFNotificationName, const void*, CFDictionaryRef) {
          auto* self = static_cast<Daemon*>(observer);
          // The notification comes before the grant is visible to the process.
          platform::on_main_at(platform::now() + std::chrono::milliseconds(500), [self] { self->retry_tap(); });
        },
        CFSTR("com.apple.accessibility.api"), nullptr, CFNotificationSuspensionBehaviorDeliverImmediately);
  }

  void retry_tap() {
    if (tap_) return;
    auto tap = platform::HotkeyTap::start(options_.listen_only, post_);
    if (!tap) return;
    tap_ = std::move(*tap);
    CFNotificationCenterRemoveEveryObserver(CFNotificationCenterGetDistributedCenter(), this);
    publish_chords();
    // Window watching failed without the grant too: start it again.
    windows_ = platform::Windows::start(post_);
    for (const auto& app : state_.apps) windows_->watch(app.pid);
    dispatch(CapabilitiesChanged{capabilities(false), platform::now()});
    platform::log(Log::Level::Info, "Accessibility granted; hotkeys are on");
  }

  Capabilities capabilities(bool prompt) const {
    Capabilities caps = platform::probe(prompt);
    caps.event_tap = tap_ != nullptr;
    return caps;
  }

  void dispatch(const Event& event) {
    Step step = reduce(std::move(state_), event);
    state_ = std::move(step.state);
    if (std::holds_alternative<ConfigLoaded>(event) || std::holds_alternative<Started>(event)) publish_chords();
    for (auto& effect : step.effects) std::visit([this](auto& e) { perform(e); }, effect);
  }

  void publish_chords() {
    if (!tap_) return;
    std::vector<Chord> chords;
    chords.reserve(state_.bindings.size());
    for (const auto& b : state_.bindings) chords.push_back(b.chord);
    tap_->set_chords(std::move(chords));
  }

  void perform(const Activate& e) { workspace_->activate(e.pid); }

  void perform(const ForceFront& e) {
    if (!workspace_->force_front(e.pid)) {
      platform::log(Log::Level::Error, std::format("SkyLight refused to bring pid {} forward", e.pid));
    }
  }

  void perform(const Launch& e) { workspace_->launch(e.app); }

  void perform(const WatchWindows& e) { windows_->watch(e.pid); }

  void perform(const UnwatchWindows& e) { windows_->unwatch(e.pid); }

  void perform(const StartDeadline& e) {
    platform::on_main_at(e.at, [this, id = e.id] { dispatch(DeadlineFired{id, platform::now()}); });
  }

  // Runs `job` on the Lua queue, which alone touches lua_.
  template <class F>
  void on_lua(F job) {
    auto* boxed = new F(std::move(job));
    dispatch_async_f(lua_queue_, boxed, [](void* context) {
      std::unique_ptr<F> j(static_cast<F*>(context));
      (*j)();
    });
  }

  config::World world() const { return {state_.front, state_.apps, state_.windows, state_.focused, state_.screens}; }

  void perform(const LoadConfig& e) {
    on_lua([this, path = e.path, w = world()] {
      auto loaded = lua_->load(path, w);
      platform::on_main([this, result = std::move(loaded)] {
        if (result) {
          dispatch(ConfigLoaded{*result, platform::now()});
        } else {
          dispatch(ConfigFailed{result.error(), platform::now()});
        }
      });
    });
  }

  void perform(const CallLua& e) {
    on_lua([this, fn = e.function, w = world()] {
      auto commands = lua_->call(fn, w);
      platform::on_main([this, result = std::move(commands)] {
        if (!result) {
          platform::log(Log::Level::Error, result.error());
          return;
        }
        for (const auto& command : *result) dispatch(ScriptCommand{command, platform::now()});
      });
    });
  }

  void perform(const Reply& e) {
    if (e.to.id.empty()) return;  // a notification
    server_->send(e.to.client, proto::reply_line(e.to.id, e.response));
  }

  void perform(const Log& e) { platform::log(e.level, e.message); }

  DaemonOptions options_;
  dispatch_queue_t lua_queue_;
  std::unique_ptr<config::Runtime> lua_;  // used on lua_queue_ only
  std::vector<dispatch_source_t> signal_sources_;
  platform::Post post_;
  State state_;
  std::unique_ptr<ipc::Server> server_;
  std::unique_ptr<platform::HotkeyTap> tap_;
  std::unique_ptr<platform::Workspace> workspace_;
  std::unique_ptr<platform::Windows> windows_;
};

}  // namespace

int run_daemon(const DaemonOptions& options) {
  // launchd starts agents with 256 file descriptors; allow more, within the
  // hard limit, so many clients cannot crowd out config loads.
  rlimit files{};
  if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 4096) {
    files.rlim_cur = std::min<rlim_t>(4096, files.rlim_max);
    setrlimit(RLIMIT_NOFILE, &files);
  }
  Daemon daemon(options);
  return daemon.run();
}

}  // namespace ssg
