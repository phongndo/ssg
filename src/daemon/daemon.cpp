// The daemon: one main thread that owns the state, feeds events to the
// reducer, and performs the effects it returns. The config's Lua lives on its
// own serial queue, so a slow config or key function never delays a key.

#include "daemon/daemon.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <future>
#include <memory>
#include <vector>

#include "config/config.hpp"
#include "core/reduce.hpp"
#include "daemon/desktop.hpp"
#include "daemon/input.hpp"
#include "daemon/lua_snapshots.hpp"
#include "daemon/subscriptions.hpp"
#include "ipc/ipc.hpp"
#include "platform/mac.hpp"
#include "record/record.hpp"

namespace ssg {
namespace {

class Daemon {
 public:
  explicit Daemon(const DaemonOptions& options)
      : options_(options),
        lua_queue_(dispatch_queue_create("dev.ssg.lua", platform::serial_queue())),
        lua_(std::make_unique<config::Runtime>()) {}

  ~Daemon() {
    dispatch_release(lua_queue_);
    if (recording_) std::fclose(recording_);
  }

  int run() {
    post_ = [this](Event event) { platform::on_main([this, e = std::move(event)] { dispatch(e); }); };

    auto server = ipc::Server::start(options_.socket_path, [this](std::uint64_t client, proto::Request request) {
      Time at = platform::now();
      platform::on_main([this, client, at, r = std::move(request)] {
        if (auto* sub = std::get_if<Subscribe>(&r.command)) {
          if (!r.id.empty()) subscriptions_.start(*server_, client, r.id, sub->channel, state_, sub->snapshot_only);
          return;
        }
        // Do not evaluate a plan against new window listings and old
        // screens, even if the requested frame appears to be a no-op.
        if (switching() &&
            (std::holds_alternative<Apply>(r.command) || std::holds_alternative<WindowFrame>(r.command) ||
             std::holds_alternative<WindowFocus>(r.command) || std::holds_alternative<Explain>(r.command))) {
          if (!r.id.empty()) server_->send(client, proto::reply_line(r.id, Failure{"busy", "Desktop is changing"}));
          return;
        }
        if (auto* explain_request = std::get_if<Explain>(&r.command)) {
          if (!r.id.empty()) {
            auto id = explain_request->id;
            if (explain_request->focused) {
              auto* window = focused_window(state_);
              if (!window || !state_.caps.accessibility) {
                server_->send(client, proto::reply_line(r.id, Failure{"no_window", "no focused window is available"}));
                return;
              }
              id = window->id;
            }
            explain(client, r.id, id);
          }
          return;
        }
        // Doctor answers with what is true now, not at start-up.
        if (std::holds_alternative<Doctor>(r.command)) refresh_access(true);
        dispatch(RequestReceived{{client, r.id}, r.command, at});
      });
    });
    if (!server) {
      platform::log(Log::Level::Error, server.error());
      return 1;
    }
    server_ = std::move(*server);
    // Only now, with the socket ours: a second daemon started by mistake
    // must not move aside the recording the running one writes.
    if (!options_.record_path.empty() && !start_recording()) return 1;

    Capabilities caps = platform::probe();
    waiting_for_access_ = !caps.accessibility;
    if (caps.accessibility || options_.listen_only) start_tap();
    watch_for_accessibility();
    caps.listen_only = options_.listen_only;
    caps.event_tap = tap_ && tap_->live();
    workspace_ = platform::Workspace::start(post_);
    windows_ = platform::Windows::start(
        post_,
        [this] {
          cancel_preview();
          update_highlight();
        },
        [this](ScreensChanged stable) { dispatch(stable); });

    platform::log(Log::Level::Info,
                  std::format("ssg {} listening on {}{}", kVersion, options_.socket_path,
                              options_.listen_only ? " (listen only: keys are reported, never swallowed)" : ""));
    dispatch(Started{workspace_->running_apps(), workspace_->front(), caps, options_.config_path, platform::now()});

    for (int sig : {SIGINT, SIGTERM}) {
      std::signal(sig, SIG_IGN);
      dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, static_cast<uintptr_t>(sig), 0,
                                                        dispatch_get_main_queue());
      dispatch_source_set_event_handler_f(source, [](void*) { platform::stop_loop(); });
      dispatch_resume(source);
      signal_sources_.push_back(source);
    }
    std::function<void()> on_access;
    if (options_.prompt && !caps.accessibility && caps.owns_permissions()) {
      on_access = [this] { refresh_access(); };
    }
    if (options_.menu && !options_.listen_only) {
      menu_ = std::make_unique<platform::StatusMenu>([this] { request_menu(); },
                                                     [this](platform::MenuAction action) { choose(action); });
    }
    platform::run_loop(on_access, menu_ != nullptr);

    stopping_.store(true);
    // Fence queued AX work before draining potentially slow Lua jobs.
    windows_->set_paused(true);
    windows_->cancel_raise();
    tap_.reset();
    menu_.reset();
    highlight_.reset();
    for (dispatch_source_t source : signal_sources_) {
      dispatch_source_cancel(source);
      dispatch_release(source);
    }
    signal_sources_.clear();
    CFNotificationCenterRemoveEveryObserver(CFNotificationCenterGetDistributedCenter(), this);
    // Let Lua finish what it is running, then close it on its own queue.
    dispatch_sync_f(lua_queue_, this, [](void* self) { static_cast<Daemon*>(self)->lua_.reset(); });
    platform::log(Log::Level::Info, "ssg stopped");
    server_.reset();  // removes the socket
    windows_.reset();
    workspace_.reset();
    return 0;
  }

 private:
  // macOS posts com.apple.accessibility.api when any app's Accessibility grant
  // changes. Keep watching after the user dismisses the setup window.
  void watch_for_accessibility() {
    CFNotificationCenterAddObserver(
        CFNotificationCenterGetDistributedCenter(), this,
        [](CFNotificationCenterRef, void* observer, CFNotificationName, const void*, CFDictionaryRef) {
          auto* self = static_cast<Daemon*>(observer);
          // The notification comes before the grant is visible to the process.
          platform::on_main_at(platform::now() + std::chrono::milliseconds(500), [self] { self->refresh_access(); });
        },
        CFSTR("com.apple.accessibility.api"), nullptr, CFNotificationSuspensionBehaviorDeliverImmediately);
  }

  void retry_tap() {
    auto retry = retry_.failed(platform::now());
    if (!retry) return;
    platform::on_main_at(retry->at, [this, ticket = retry->ticket] {
      if (retry_.take(ticket)) refresh_access();
    });
  }

  void start_tap() {
    const auto serial = ++tap_serial_;
    auto lost = [this, serial] {
      platform::on_main([this, serial] {
        if (serial != tap_serial_ || !tap_) return;
        tap_.reset();
        platform::log(Log::Level::Error, "Shortcut listener stopped. Retrying automatically.");
        dispatch(CapabilitiesChanged{capabilities(), platform::now()});
        retry_tap();
      });
    };
    auto motion = [this, serial] {
      platform::on_main([this, serial] {
        if (serial == tap_serial_) drag_motion();
      });
    };
    auto post = [this, serial](Event event) {
      platform::on_main([this, serial, e = std::move(event)] {
        if (serial != tap_serial_ || !tap_ || state_.paused) return;
        // A press queued before a quick pause/resume must not fire afterwards.
        if (std::visit([](const auto& item) { return item.at; }, e) < accept_input_after_) return;
        dispatch(e);
      });
    };
    auto result = platform::HotkeyTap::start(options_.listen_only, std::move(post), std::move(lost), std::move(motion));
    if (!result) {
      platform::log(Log::Level::Error, result.error());
      retry_tap();
      return;
    }
    tap_ = std::move(*result);
    retry_.reset();
    publish_chords();
  }

  Capabilities capabilities() const {
    Capabilities caps = platform::probe();
    caps.listen_only = options_.listen_only;
    caps.event_tap = tap_ && tap_->live();
    return caps;
  }

  void refresh_access(bool reporting = false) {
    Capabilities caps = capabilities();
    // A fast observer may take its first inventory inside watch(). Use
    // the time we observed the grant, before starting any new observer.
    const auto observed = platform::now();
    // Doctor can observe a changed grant before the notification arrives.
    // Keep the observers in sync without bypassing normal retry backoff.
    if (reporting && waiting_for_access_ != caps.accessibility)
      return dispatch(CapabilitiesChanged{std::move(caps), observed});
    if (waiting_for_access_ == caps.accessibility) {
      waiting_for_access_ = !caps.accessibility;
      for (const auto& app : state_.apps) {
        if (waiting_for_access_)
          windows_->unwatch(app.pid);
        else
          windows_->watch(app.pid);
      }
      platform::log(Log::Level::Info, waiting_for_access_ ? "Accessibility revoked" : "Accessibility granted");
    }
    bool eligible = caps.accessibility || options_.listen_only;
    if (tap_ && (!eligible || !caps.event_tap)) {
      ++tap_serial_;
      tap_.reset();
      caps.event_tap = false;
      dispatch(CapabilitiesChanged{caps, observed});
    }
    if (!eligible)
      retry_.reset();
    else if (!tap_)
      start_tap();
    caps.event_tap = tap_ && tap_->live();
    dispatch(CapabilitiesChanged{std::move(caps), observed});
  }

  void explain(std::uint64_t client, const std::string& request_id, WindowId id) {
    auto win = std::ranges::find(state_.windows, id, &Window::id);
    if (win == state_.windows.end()) {
      server_->send(client, proto::reply_line(request_id, Failure{"no_window", "window is no longer visible"}));
      return;
    }
    auto snapshot = snapshots_.capture([this](config::World& world) { world.read(state_); });
    if (!snapshot) {
      server_->send(client, proto::reply_line(request_id, Failure{"busy", "all Lua snapshots in use"}));
      return;
    }
    on_lua([this, snapshot = std::move(snapshot), client, request_id, id, serial = access_serial_.load(),
            window = proto::state_window_json(state_, *win)] {
      auto policy = lua_->explain(id, *snapshot);
      if (serial != access_serial_) {
        server_->send(client, proto::reply_line(request_id, Failure{"accessibility", "SSG lost Accessibility access"}));
        return;
      }
      if (!policy) {
        server_->send(client, proto::reply_line(request_id, Failure{"lua_error", policy.error()}));
        return;
      }
      server_->send(client, proto::explain_line(request_id, window, *policy));
    });
  }

  bool switching() const { return windows_->transitioning(); }

  void request_menu() {
    const auto request = ++menu_request_;
    menu_epoch_ = windows_->layout_epoch();
    menu_config_ = config_serial_;
    menu_window_ = {};
    if (const auto* w = focused_window(state_)) menu_window_ = {w->id, w->generation};
    if (switching() || !state_.caps.accessibility || !state_.config.loaded) return show_menu(request, {});
    auto world = snapshots_.capture([this](config::World& w) { w.read(state_); });
    if (!world) return show_menu(request, {});
    on_lua([this, request, world = std::move(world)] {
      auto status = lua_->tile_status(*world);
      platform::on_main([this, request, result = std::move(status)] {
        if (request == menu_request_) show_menu(request, result.value_or(std::nullopt));
      });
    });
    // A slow user callback must never block the Pause or Reload controls.
    platform::on_main_at(platform::now() + std::chrono::milliseconds(100), [this, request] {
      if (request == menu_request_) show_menu(request, {});
    });
  }

  bool menu_current() const {
    const auto* w = focused_window(state_);
    return windows_->layout_epoch() == menu_epoch_ && config_serial_ == menu_config_ &&
           (w ? w->id == menu_window_.id && w->generation == menu_window_.generation : !menu_window_.id);
  }

  void show_menu(std::uint64_t request, const std::optional<config::TileStatus>& tiles) {
    if (!menu_ || request != menu_request_) return;
    ++menu_request_;
    auto caps = capabilities();
    const auto* status = tiles && menu_current() ? &*tiles : nullptr;
    menu_->show(menu_state(state_, caps, status, focus_outline_, switching()));
  }

  void inspect_window() {
    if (switching()) return menu_->notice("The desktop is changing. Try again in a moment.");
    auto win = std::ranges::find(state_.windows, menu_window_.id, &Window::id);
    if (win == state_.windows.end() || win->generation != menu_window_.generation || !state_.caps.accessibility)
      return menu_->notice("The focused window is no longer available.");
    auto world = snapshots_.capture([this](config::World& w) { w.read(state_); });
    if (!world) return menu_->notice("The configuration is busy. Try again in a moment.");
    on_lua([this, window = *win, world = std::move(world), serial = access_serial_.load()] {
      auto result = lua_->explain(window.id, *world);
      if (!result) {
        platform::on_main([this, error = result.error()] { menu_->notice(error); });
        return;
      }
      auto info = inspection(window, *world, *result);
      platform::on_main([this, info = std::move(info), serial] {
        if (serial == access_serial_) menu_->inspect(info);
      });
    });
  }

  void menu_layout(std::string_view action) {
    if (!menu_current() || state_.paused || !state_.caps.accessibility || (menu_epoch_ & 1))
      return menu_->notice("The desktop changed. Open the menu again to use its current layout.");
    auto world = snapshots_.capture([this](config::World& w) { w.read(state_); });
    if (!world) return menu_->notice("The configuration is busy. Try again in a moment.");
    on_lua([this, action, world = std::move(world), epoch = menu_epoch_, session = input_session_.load()] {
      if (session != input_session_ || stopping_.load()) return;
      auto commands = lua_->tile_action(action, *world);
      platform::on_main([this, result = std::move(commands), epoch, session]() mutable {
        if (!result) return menu_->notice(result.error());
        apply_lua(std::move(result), epoch, session);
      });
    });
  }

  void choose(platform::MenuAction action) {
    using enum platform::MenuAction;
    switch (action) {
      case Pause: return dispatch(ScriptCommand{ssg::Pause{}, platform::now()});
      case Resume: return dispatch(ScriptCommand{ssg::Resume{}, platform::now()});
      case Inspect: return inspect_window();
      case Stack: return menu_layout("stack");
      case Split: return menu_layout("bsp");
      case Scroll: return menu_layout("scroll");
      case Undo: return menu_layout("undo");
      case Redo: return menu_layout("redo");
      case Outline: focus_outline_ = !focus_outline_; return update_highlight();
      case Reload: return dispatch(ScriptCommand{ssg::Reload{}, platform::now()});
      case Quit: return platform::stop_loop();
      case Access: {
        auto caps = capabilities();
        if (caps.accessibility) return refresh_access();
        if (caps.owns_permissions()) return platform::show_setup([this] { refresh_access(); });
        return menu_->notice(
            "This foreground daemon uses its terminal’s Accessibility access. "
            "Run “ssg service start” after quitting to set up SSG’s own grant.");
      }
    }
  }

  void update_highlight() {
    auto target = drop_target_;
    if (state_.paused || !state_.caps.accessibility || (windows_->layout_epoch() & 1))
      target.reset();
    else if (!target && focus_outline_)
      target = highlight_target(state_, highlight_style_);
    if (target && !highlight_) highlight_ = std::make_unique<platform::Highlight>();
    if (highlight_) highlight_->update(target);
  }

  void cancel_preview() {
    ++drag_ticket_;
    gesture_.reset();
    preview_.reset();
    if (tap_) (void)tap_->drag(false);
    if (drop_target_) {
      drop_target_.reset();
      update_highlight();
    }
  }

  void drag_motion(bool check_bounds = false) {
    if (!tap_ || !gesture_ || !state_.pointer_down || state_.paused || !state_.caps.accessibility) return;
    auto sample = tap_->drag(preview_ && !preview_->zones.empty());
    if (!sample || sample->pressed != *gesture_) return;
    const auto epoch = windows_->layout_epoch();
    if ((epoch & 1) || (preview_ && epoch != preview_->epoch)) return cancel_preview();
    if (preview_) {
      if (preview_->zones.empty()) return;  // one projection already in flight
      auto target = preview_->target(state_, sample->x, sample->y);
      if (target != drop_target_) {
        drop_target_ = target;
        update_highlight();
      }
      return;
    }

    auto id = sample->window;
    if (!id && state_.dragged.size() == 1) id = *state_.dragged.begin();
    if (!id) {
      // Session taps can run before WindowServer assigns the recipient.
      // The hit and translation checks below still have to agree.
      if (const auto* focused = focused_window(state_)) id = focused->id;
    }
    auto w = std::ranges::find(state_.windows, id, &Window::id);
    if (w == state_.windows.end() || state_.framing.contains(id)) return;
    auto home = state_.homes.find(id);
    if (home == state_.homes.end() || (!contains_point(w->frame, state_.pointer_x, state_.pointer_y) &&
                                       !contains_point(home->second, state_.pointer_x, state_.pointer_y)))
      return;
    if (!state_.dragged.contains(id)) {
      if (!check_bounds) {
        // Only one fallback read per gesture. Many apps wait until release
        // to post AXMoved, so give WindowServer a frame to reflect the move.
        platform::on_main_at(platform::now() + std::chrono::milliseconds(45), [this, ticket = drag_ticket_] {
          if (ticket == drag_ticket_ && !preview_) drag_motion(true);
        });
        return;
      }
      auto observed = platform::drag_bounds(id, w->pid);
      if (!observed || !translating(*observed, w->frame) || !translating(*observed, home->second)) return;
    } else if (!translating(w->frame, home->second)) {
      return;
    }

    auto world = snapshots_.capture([this](config::World& value) { value.read(state_); });
    if (!world) return cancel_preview();
    preview_.emplace();
    preview_->source = id;
    preview_->generation = w->generation;
    preview_->epoch = epoch;
    on_lua([this, id, ticket = drag_ticket_, world = std::move(world)] {
      auto zones = lua_->drop_zones(id, *world);
      platform::on_main([this, ticket, zones = std::move(zones)]() mutable {
        if (ticket != drag_ticket_ || !preview_) return;
        if (!zones || !preview_->prepare(state_.screens, std::move(*zones))) return cancel_preview();
        drag_motion();
      });
    });
  }

  void update_drag(const Event& event) {
    if (auto* pointer = std::get_if<PointerChanged>(&event)) {
      if (gesture_) cancel_preview();
      if (pointer->down && state_.pointer_down && !options_.listen_only &&
          std::ranges::any_of(state_.hooks, [](const Hook& hook) { return hook.event == kWindowChanged; }))
        gesture_ = pointer->at;
      return;
    }
    if (!gesture_) return;
    if (!state_.pointer_down || !state_.caps.accessibility || std::holds_alternative<ScreensChanged>(event) ||
        std::holds_alternative<ConfigLoaded>(event) || std::holds_alternative<KeyDown>(event) ||
        std::holds_alternative<AppHidden>(event) || std::holds_alternative<AppTerminated>(event) ||
        std::holds_alternative<WindowFramed>(event) || std::holds_alternative<ScriptCommand>(event))
      return cancel_preview();
    if (auto* update = std::get_if<WindowUpdated>(&event)) {
      const auto id = update->window.id;
      if (!preview_ && state_.dragged.contains(id)) return drag_motion();
      if (!preview_) return;
      if (preview_->source == id) {
        auto home = state_.homes.find(id);
        if (home == state_.homes.end() || !translating(update->window.frame, home->second)) return cancel_preview();
        if (drop_target_) drag_motion();
      } else if (std::ranges::any_of(preview_->zones, [id](const auto& zone) { return zone.id == id; })) {
        cancel_preview();
      }
    } else if (std::holds_alternative<WindowsListed>(event)) {
      if (preview_)
        cancel_preview();
      else if (!state_.dragged.empty())
        drag_motion();
    }
  }

  void dispatch(const Event& event) {
    const bool had_access = state_.caps.accessibility;
    const bool was_paused = state_.paused;
    if (recording_) write_record(event);
    const bool raising = state_.focusing && state_.focusing->phase == PendingFocus::Phase::Raising;
    auto effects = reduce_in_place(state_, event);
    if (had_access && !state_.caps.accessibility) {
      ++input_session_;
      ++access_serial_;
      ++config_serial_;
      before_pause_.reset();
      needs_reconcile_ = false;
      deferred_.clear();
      if (menu_) menu_->dismiss_inspection();
    }
    if (was_paused != state_.paused) {
      ++input_session_;
      if (menu_) menu_->set_paused(state_.paused);
      windows_->set_paused(state_.paused);
      accept_input_after_ = platform::now();
      publish_chords();
      if (state_.paused && !before_pause_ && state_.caps.accessibility)
        before_pause_ = std::make_shared<const config::Lifetimes>(config::lifetimes(state_));
      if (!state_.paused) needs_reconcile_ = true;
    }
    if (std::holds_alternative<ConfigLoaded>(event)) {
      ++config_serial_;
      deferred_.clear();
      if (before_pause_ && !state_.paused) needs_reconcile_ = true;
    }
    update_drag(event);
    if (was_paused != state_.paused || may_change_highlight(state_, event)) update_highlight();
    if (raising && !state_.focusing) windows_->cancel_raise();
    check(event);
    subscriptions_.publish(*server_, state_, event);
    if (std::holds_alternative<ConfigLoaded>(event) || std::holds_alternative<Started>(event)) publish_chords();
    const auto* screens = std::get_if<ScreensChanged>(&event);
    const bool settled = screens && screens->force_reflow;
    // If pause overlaps a refresh, the pending creations still belong
    // to the pre-pause session. Deliver them only once both gates open.
    if ((settled || was_paused) && !state_.paused && !switching()) deferred_.flush(state_, effects);
    if (!switching() &&
        std::ranges::any_of(effects, [](const Effect& e) { return std::holds_alternative<CallLua>(e); })) {
      snapshot_ = snapshots_.capture([this](config::World& w) { w.read(state_); });
      if (!snapshot_ && !lua_overloaded_) {
        platform::log(Log::Level::Error, "Lua is behind; skipping key and hook callbacks until a snapshot is free");
      }
      lua_overloaded_ = !snapshot_;
    }
    const auto count = config::batch_size(effects);
    batch_ = count ? config::Batch{++next_batch_, 0, count} : config::Batch{};
    for (auto& effect : effects) std::visit([this](auto& e) { perform(e); }, effect);
    snapshot_.reset();
    if (settled) needs_reconcile_ = true;
    if (needs_reconcile_) reconcile();
  }

  // The reducer's invariants, checked after every step: microseconds for a
  // few dozen windows. A broken one is a bug in ssg; log it once until the
  // state is consistent again, and stop a debug build at it.
  void check(const Event& event) {
    auto broken = invariants_.check(state_);
    if (broken && !broken_) {
      platform::log(Log::Level::Error, std::format("invariant broken after event #{} ({}): {}", event.index(),
                                                   event_name(event), *broken));
      assert(false && "a reducer invariant broke; see the log");
    }
    broken_ = broken.has_value();
  }

  void publish_chords() {
    if (!tap_) return;
    std::vector<Chord> chords;
    chords.reserve(state_.bindings.size());
    if (!state_.paused) {
      for (const auto& b : state_.bindings) chords.push_back(b.chord);
    }
    tap_->set_chords(std::move(chords));
  }

  void perform(const Activate& e) { workspace_->activate(e.pid); }

  void perform(const Reopen& e) { workspace_->reopen(e.pid); }

  void perform(const MoveWindow& e) { windows_->set_frame(e.pid, e.id, e.target, e.seq, e.generation); }

  void perform(const RaiseWindow& e) { windows_->raise(e.pid, e.id, e.seq, e.generation); }
  void perform(const VerifyFocus& e) { windows_->verify_focus(e.pid, e.seq); }

  void perform(const ForceFront& e) {
    if (!workspace_->force_front(e.pid)) {
      platform::log(Log::Level::Error, std::format("SkyLight refused to bring pid {} forward", e.pid));
    }
  }

  void perform(const Launch& e) { workspace_->launch(e.app); }

  void perform(const WatchWindows& e) {
    if (!waiting_for_access_) windows_->watch(e.pid);
  }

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

  void perform(const LoadConfig& e) {
    on_lua([this, path = e.path] {
      // Read the world only now, on the main queue: Lua jobs queued before
      // this load have posted their commands there (store.set among them),
      // and those must land before the config reads the store back.
      if (stopping_.load()) return;
      // A reload can race SIGTERM. Never dispatch_sync to a main thread
      // that is itself draining this queue during shutdown.
      auto read = std::make_shared<std::promise<config::World>>();
      auto world = read->get_future();
      platform::on_main([this, read] {
        config::World value;
        value.read(state_);
        read->set_value(std::move(value));
      });
      while (world.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (stopping_.load()) return;
      }
      auto loaded = lua_->load(path, world.get());
      platform::on_main([this, result = std::move(loaded)] {
        if (result) {
          focus_outline_ = result->highlight.has_value();
          highlight_style_ = result->highlight.value_or(HighlightStyle{});
          dispatch(ConfigLoaded{result->bindings, result->hooks, platform::now()});
        } else {
          dispatch(ConfigFailed{result.error(), platform::now()});
        }
      });
    });
  }

  using Commands = std::expected<std::vector<Command>, std::string>;

  bool apply_lua(Commands commands, std::uint64_t epoch, std::uint64_t session) {
    if (!commands) {
      platform::log(Log::Level::Error, commands.error());
      return false;
    }
    auto current = [&] {
      return session == input_session_ && !state_.paused && !(epoch & 1) && epoch == windows_->layout_epoch();
    };
    for (const auto& command : *commands) {
      // An earlier command can itself pause SSG. A worker can report
      // desktop motion even during this main-thread dispatch loop.
      if (!current()) return false;
      dispatch(ScriptCommand{command, platform::now()});
    }
    return current();
  }

  void perform(const CallLua& e) {
    if (switching()) {
      if (!deferred_.keep(state_, e))
        platform::log(Log::Level::Error, "Too many callbacks while the desktop is changing");
      return;
    }
    if (!snapshot_) return;
    ++batch_.index;
    on_lua([this, fn = e.function, window = e.window, gone = e.gone, w = snapshot_, batch = batch_,
            epoch = windows_->layout_epoch(), session = input_session_.load()] {
      if (session != input_session_ || stopping_.load()) return;
      auto commands = lua_->call(fn, *w, std::chrono::milliseconds(200), window, gone, batch);
      platform::on_main([this, result = std::move(commands), epoch, session]() mutable {
        apply_lua(std::move(result), epoch, session);
      });
    });
  }

  void reconcile() {
    const auto epoch = windows_->layout_epoch();
    if (state_.paused || (epoch & 1) || !state_.config.loaded || state_.screens.empty() || waiting_for_access_) return;
    auto world = snapshots_.capture([this](config::World& w) { w.read_for_reconcile(state_); });
    if (!world) {
      // Bound memory even if a client toggles rapidly behind slow callbacks.
      if (!reconcile_retry_) {
        reconcile_retry_ = true;
        platform::on_main_at(platform::now() + std::chrono::milliseconds(50), [this] {
          reconcile_retry_ = false;
          if (needs_reconcile_) reconcile();
        });
      }
      return;
    }
    needs_reconcile_ = false;
    // Keep the original lifetimes until the main queue accepts the
    // result. A second pause or Desktop change can interrupt this one.
    on_lua([this, world = std::move(world), before = before_pause_, epoch, session = input_session_.load()] {
      if (stopping_.load() || session != input_session_) return;
      auto commands = lua_->reconcile(*world, before.get());
      platform::on_main([this, result = std::move(commands), before, epoch, session]() mutable {
        if (session != input_session_ || epoch != windows_->layout_epoch()) return;
        // A successful no-op (including a config without a tiler) also
        // finishes this pause. Never enroll those windows on a later load.
        if (apply_lua(std::move(result), epoch, session) && before == before_pause_) before_pause_.reset();
      });
    });
  }

  void perform(const Reply& e) {
    if (e.to.id.empty()) return;  // a notification
    server_->send(e.to.client, proto::reply_line(e.to.id, e.response));
  }

  void perform(const ReplyState& e) {
    if (e.to.id.empty()) return;
    server_->send(e.to.client, proto::state_line(e.to.id, state_));
  }

  void perform(const Log& e) { platform::log(e.level, e.message); }

  bool start_recording() {
    // launchd restarts a daemon that crashed, and the new one must not wipe
    // the events that led up to the crash: the last recording moves aside.
    const std::string& path = options_.record_path;
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0) {
      // Only a regular file is a recording; anything else is not ssg's to move.
      if (!S_ISREG(st.st_mode)) {
        platform::log(Log::Level::Error, std::format("cannot record to {}: it exists and is not a file", path));
        return false;
      }
      if (st.st_size > 0) {
        std::string previous = path + ".prev";
        if (std::rename(path.c_str(), previous.c_str()) != 0) {
          // Truncating now would erase the only copy of the last recording.
          platform::log(Log::Level::Error, std::format("cannot keep the last recording as {}: {}; not recording",
                                                       previous, std::strerror(errno)));
          return false;
        }
        platform::log(Log::Level::Info, std::format("kept the last recording as {}", previous));
      }
    }
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    // open's mode applies only to a file it creates.
    if (fd >= 0 && ::fchmod(fd, 0600) != 0) {
      ::close(fd);
      fd = -1;
    }
    if (fd < 0 || !(recording_ = fdopen(fd, "w"))) {
      platform::log(Log::Level::Error,
                    std::format("cannot record to {}: {}", options_.record_path, std::strerror(errno)));
      if (fd >= 0) ::close(fd);
      return false;
    }
    // A line at a time, so a crash loses nothing that led up to it.
    setvbuf(recording_, nullptr, _IOLBF, 0);
    platform::log(Log::Level::Info, std::format("recording events to {}", options_.record_path));
    return true;
  }

  void write_record(const Event& event) {
    std::string text = record::line(event);
    recorded_ += text.size() + 1;
    if (recorded_ > kMaxRecording) {
      platform::log(Log::Level::Error,
                    std::format("stopped recording: {} reached {} MiB", options_.record_path, kMaxRecording >> 20));
      std::fclose(std::exchange(recording_, nullptr));
      return;
    }
    std::fputs(text.c_str(), recording_);
    std::fputc('\n', recording_);
  }

  std::FILE* recording_ = nullptr;
  std::size_t recorded_ = 0;
  DaemonOptions options_;
  dispatch_queue_t lua_queue_;
  std::unique_ptr<config::Runtime> lua_;  // used on lua_queue_ only
  Subscriptions subscriptions_;
  config::Batch batch_;
  std::uint64_t next_batch_ = 0;
  LuaSnapshots snapshots_;
  std::shared_ptr<const config::World> snapshot_;  // shared by every callback for the current event
  std::vector<dispatch_source_t> signal_sources_;
  platform::Post post_;
  std::atomic<std::uint64_t> input_session_{0};
  std::atomic<std::uint64_t> access_serial_{0};
  DeferredHooks deferred_;
  Time accept_input_after_{};
  TapRetry retry_;
  std::uint64_t tap_serial_ = 0;
  std::shared_ptr<const config::Lifetimes> before_pause_;
  std::unique_ptr<platform::StatusMenu> menu_;
  std::uint64_t menu_request_ = 0;
  std::uint64_t menu_epoch_ = 0;
  std::uint64_t menu_config_ = 0;
  std::uint64_t config_serial_ = 0;
  WindowFocus menu_window_{};
  std::uint64_t drag_ticket_ = 0;
  std::optional<Time> gesture_;
  std::optional<DragPreview> preview_;
  std::optional<HighlightTarget> drop_target_;
  State state_;
  InvariantChecker invariants_;
  std::unique_ptr<ipc::Server> server_;
  std::unique_ptr<platform::HotkeyTap> tap_;
  std::unique_ptr<platform::Workspace> workspace_;
  std::unique_ptr<platform::Windows> windows_;
  HighlightStyle highlight_style_;
  std::unique_ptr<platform::Highlight> highlight_;
  bool broken_ = false;  // an invariant is broken and has been logged
  bool lua_overloaded_ = false;
  bool waiting_for_access_ = false;
  std::atomic<bool> stopping_{false};
  bool needs_reconcile_ = false;
  bool reconcile_retry_ = false;
  bool focus_outline_ = false;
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
