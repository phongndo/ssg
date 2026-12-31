#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/model.hpp"
#include "ipc/ipc.hpp"

namespace ssg {

// Owned by the main thread. Each socket has one subscription, starting at
// sequence zero. The comparison copy is shared by all subscribers.
class Subscriptions {
 public:
  void start(ipc::Server& server, std::uint64_t client, std::string_view request_id, std::string_view channel,
             const State& state, bool snapshot_only = false);
  void publish(ipc::Server& server, const State& state, const Event& event);

 private:
  struct Listener {
    std::weak_ptr<const void> connection;
    unsigned mask = 0;
    std::uint64_t seq = 0;
  };
  struct Row {
    Window window;
    std::optional<Rect> home;
    bool focused = false;
    bool seen = false;
  };
  struct Focus {
    Pid pid = 0;
    WindowId id = 0;
    std::uint64_t generation = 0;

    friend bool operator==(const Focus&, const Focus&) = default;
  };

  std::map<std::uint64_t, Listener> listeners_;
  std::vector<RunningApp> apps_;
  std::vector<Screen> screens_;
  std::optional<Focus> focus_;
  std::unordered_map<WindowId, Row> windows_;
  std::vector<WindowId> order_;

  unsigned prune();
  static Focus current(const State& state);
  std::string changed_windows(const State& state, bool snapshot, bool apps_changed, bool snapshot_only);
  void broadcast(ipc::Server& server, const State& state, std::string_view request_id, std::uint64_t client,
                 unsigned once = 0);
};

}  // namespace ssg
