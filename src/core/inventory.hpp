#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <set>
#include <vector>

#include "core/model.hpp"

namespace ssg {

// Used by one app's AX worker. A burst of near-simultaneous notifications
// isn't independent evidence. Delay the confirmation read, never admission.
inline constexpr auto kConfirmMissing = std::chrono::milliseconds(100);
// AppKit can omit the live window for the entire full-screen animation.
// Keep retrying at the usual cadence, but bound the wait for a Space.
inline constexpr auto kConfirmSpaceTransition = std::chrono::seconds(1);

using WindowOwners = FlatMap<WindowId, Pid>;

// A malformed AX sibling or a capped list makes omission inconclusive.
// A successful WindowServer lookup provides independent evidence for each
// missing id. A failed lookup says nothing, even if other ids were resolved.
inline bool independently_missing(WindowId id, Pid pid, const std::optional<WindowOwners>& owners, bool exists) {
  if (!owners) return false;
  auto it = owners->find(id);
  // A different owner is positive evidence of reuse. An absent entry
  // counts only if the separate existence check also found no window.
  return it == owners->end() ? !exists : it->second != pid;
}

class MissingWindows {
 public:
  enum class Disposition { Unconfirmed, Elsewhere, Closed };

  // A Space belongs to a window number, not necessarily to this app any
  // more. A confirmed owner mismatch takes precedence over Space membership.
  Disposition classify(WindowId id, Pid pid, Time at, bool complete, const std::optional<WindowOwners>& owners,
                       bool exists, std::uint64_t space, const std::set<std::uint64_t>& showing) {
    const bool missing = independently_missing(id, pid, owners, exists);
    if (!missing && space && !showing.contains(space)) {
      seen(id);
      return Disposition::Elsewhere;
    }
    const bool between_spaces = exists && !missing && !space;
    return confirmed(id, complete || missing, at, between_spaces) ? Disposition::Closed : Disposition::Unconfirmed;
  }

  bool pending() const { return !first_miss_.empty(); }

  void seen(WindowId id) { first_miss_.erase(id); }

  bool confirmed(WindowId id, bool reliable, Time now, bool between_spaces = false) {
    if (!reliable) {
      first_miss_.erase(id);
      return false;
    }
    auto [entry, first] = first_miss_.try_emplace(id, now);
    const auto delay = between_spaces ? kConfirmSpaceTransition : kConfirmMissing;
    if (first || now - entry->second < delay) return false;
    first_miss_.erase(entry);
    return true;
  }

 private:
  FlatMap<WindowId, Time> first_miss_;
};

// Main-thread transitions, worker-thread checks. Odd revisions block
// operations. Invalidate queued work on both edges, including a transition
// which starts and finishes while a worker is still blocked in AX.
class LayoutGate {
 public:
  std::uint64_t layout_epoch() const { return layouts_.load(); }
  std::uint64_t inventory_epoch() const { return inventories_.load(); }
  bool writable(std::uint64_t epoch) const { return !(epoch & 1) && epoch == layout_epoch(); }
  bool readable(std::uint64_t epoch) const { return !(epoch & 1) && epoch == inventory_epoch(); }

  // Main thread only below here. Pause keeps window tracking alive.
  void set_paused(bool paused) {
    if (paused_ == paused) return;
    paused_ = paused;
    advance();
  }

  bool transitioning() const { return phase_ != Phase::Stable; }
  bool moving() const { return phase_ == Phase::Moving; }
  bool refreshing() const { return phase_ == Phase::Refreshing; }

  bool degraded() const { return phase_ == Phase::Degraded; }

  // True only on the first edge of a transition. A second notification
  // during inventory refresh invalidates the refresh without another edge.
  bool begin() {
    if (moving() || degraded()) return false;
    const bool entering = phase_ == Phase::Stable;
    phase_ = Phase::Moving;
    advance();
    ++inventories_;
    return entering;
  }

  // An unusable or oscillating display must not suspend AX observation
  // forever. Reopen reads but keep writes fenced until screens are stable.
  bool degrade() {
    if (!moving()) return false;
    phase_ = Phase::Degraded;
    ++inventories_;
    return true;
  }

  // Reopen reads first. The previous layout stays invalid until these
  // inventories have had a chance to update the reducer.
  std::uint64_t refresh() {
    if (moving() || degraded()) {
      // Invalidate any observation that started on an unverified layout.
      inventories_.fetch_add(degraded() ? 2 : 1);
      phase_ = Phase::Refreshing;
    }
    return inventory_epoch();
  }

  bool settle(std::uint64_t inventory) {
    if (!refreshing() || !readable(inventory)) return false;
    phase_ = Phase::Stable;
    advance();
    return true;
  }

 private:
  enum class Phase { Stable, Moving, Degraded, Refreshing };
  void advance() {
    const bool blocked = paused_ || phase_ != Phase::Stable;
    layouts_.store((layout_epoch() | 1) + 1 + static_cast<std::uint64_t>(blocked));
  }
  std::atomic<std::uint64_t> layouts_{0}, inventories_{0};
  Phase phase_ = Phase::Stable;
  bool paused_ = false;
};

// A normal Dock strip, hidden wallpaper or another app at the same layer
// must not be confused with a full-display Mission Control overlay.
enum class OverlayOwner { Dock, WindowManager, Other };

inline bool mission_overlay(OverlayOwner owner, int layer, Rect overlay, Rect display) {
  if (!((owner == OverlayOwner::Dock && layer == 20) || (owner == OverlayOwner::WindowManager && layer == 19)))
    return false;
  return display.w > 0 && display.h > 0 && overlay.x <= display.x + 1 && overlay.y <= display.y + 1 &&
         overlay.x + overlay.w >= display.x + display.w - 1 && overlay.y + overlay.h >= display.y + display.h - 1;
}

// NSScreen and SkyLight can disagree while a monitor is being reconfigured.
// Publish an initial usable snapshot promptly. Subsequent changes require two
// matching observations. Bounded retries prevent an oscillating monitor from
// leaving all of the other apps' window lists suspended.
class ScreenSamples {
 public:
  enum class Result { Wait, Publish, Keep };

  // An incoming display notification invalidates the candidate, but it
  // cannot reset the retry count and starve inventory during a storm.
  void interrupt() {
    verifying_ = true;
    candidate_.clear();
  }

  std::chrono::milliseconds retry_delay() {
    const auto delay = retry_;
    retry_ = std::min(2 * retry_, std::chrono::milliseconds(2000));
    return delay;
  }
  bool current(const std::vector<Screen>& sample) const {
    return !verifying_ && !published_.empty() && sample == published_;
  }

  Result read(const std::vector<Screen>& sample, bool require_spaces) {
    const bool usable = !sample.empty() && std::ranges::all_of(sample, [](const Screen& screen) {
      auto valid = [](Rect r) {
        return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.w) && std::isfinite(r.h) && r.w > 0 &&
               r.h > 0;
      };
      return screen.id && valid(screen.frame) && valid(screen.visible);
    });
    // During a transition the previous geometry can also be one half of
    // an oscillating pair. Do not start an AX refresh on every other tick.
    if (usable && sample == published_ && (!verifying_ || sample == candidate_)) return accept(sample);
    bool ready = usable && (!require_spaces ||
                            std::ranges::all_of(sample, [](const Screen& screen) { return screen.space != 0; }));
    if (ready && ((!verifying_ && published_.empty()) || sample == candidate_)) return accept(sample);
    verifying_ = true;
    if (++attempts_ == 8) {
      // SkyLight may remain unavailable even on a functioning display.
      // Publish repeated usable geometry if all we lack is Space IDs.
      if (usable && sample == candidate_) return accept(sample);
      reset();
      return Result::Keep;
    }
    candidate_ = sample;
    return Result::Wait;
  }

 private:
  void reset() {
    attempts_ = 0;
    candidate_.clear();
  }

  Result accept(const std::vector<Screen>& screens) {
    reset();
    retry_ = std::chrono::milliseconds(250);
    verifying_ = false;
    if (published_ == screens) return Result::Keep;
    published_ = screens;
    return Result::Publish;
  }

  std::vector<Screen> published_;
  std::vector<Screen> candidate_;
  bool verifying_ = false;
  int attempts_ = 0;
  std::chrono::milliseconds retry_{250};
};

}  // namespace ssg
