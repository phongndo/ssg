#include "platform/spaces.hpp"

#include <ApplicationServices/ApplicationServices.h>
#include <dlfcn.h>

#include <atomic>
#include <mutex>
#include <vector>

namespace ssg::platform::spaces {
namespace {

using MainConnection = int (*)();
using SpacesForWindows = CFArrayRef (*)(int connection, int mask, CFArrayRef windows);
using DisplayAnimating = bool (*)(int connection, CFStringRef display);
using DisplayCurrentSpace = std::uint64_t (*)(int connection, CFStringRef display);
using ActiveSpace = std::uint64_t (*)(int connection);
using WindowOwner = CGError (*)(int connection, std::uint32_t window, int* owner_cid);

struct SkyLight {
  MainConnection connection = nullptr;
  SpacesForWindows spaces_for_windows = nullptr;
  DisplayAnimating display_animating = nullptr;
  DisplayCurrentSpace display_current_space = nullptr;
  ActiveSpace active_space = nullptr;
  WindowOwner window_owner = nullptr;
  int cid = 0;

  bool ok() const { return connection && spaces_for_windows && display_current_space && cid != 0; }
};

const SkyLight& skylight() {
  static const SkyLight fns = [] {
    SkyLight s;
    void* lib = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    if (!lib) return s;
    s.connection = reinterpret_cast<MainConnection>(dlsym(lib, "SLSMainConnectionID"));
    s.spaces_for_windows = reinterpret_cast<SpacesForWindows>(dlsym(lib, "SLSCopySpacesForWindows"));
    s.display_animating = reinterpret_cast<DisplayAnimating>(dlsym(lib, "SLSManagedDisplayIsAnimating"));
    s.display_current_space = reinterpret_cast<DisplayCurrentSpace>(dlsym(lib, "SLSManagedDisplayGetCurrentSpace"));
    s.active_space = reinterpret_cast<ActiveSpace>(dlsym(lib, "SLSGetActiveSpace"));
    s.window_owner = reinterpret_cast<WindowOwner>(dlsym(lib, "SLSGetWindowOwner"));
    if (s.connection) s.cid = s.connection();
    return s;
  }();
  return fns;
}

// Cached active display list and UUID strings, invalidated whenever macOS
// reconfigures displays. Avoids repeated CoreGraphics IPC + CFUUID allocations
// on every app activation.
struct DisplayCache {
  struct Entry {
    CGDirectDisplayID id = 0;
    CFStringRef uuid = nullptr;
  };

  std::mutex mu;
  std::atomic<bool> dirty{true};
  std::atomic<bool> reconfiguring{false};
  std::vector<Entry> entries;

  DisplayCache() { CGDisplayRegisterReconfigurationCallback(&DisplayCache::on_reconfig, this); }

  ~DisplayCache() {
    CGDisplayRemoveReconfigurationCallback(&DisplayCache::on_reconfig, this);
    clear_unlocked();
  }

  DisplayCache(const DisplayCache&) = delete;
  DisplayCache& operator=(const DisplayCache&) = delete;

  static void on_reconfig(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void* ctx) {
    auto& cache = *static_cast<DisplayCache*>(ctx);
    if (flags & kCGDisplayBeginConfigurationFlag) {
      cache.reconfiguring = true;
      return;
    }
    cache.dirty.store(true, std::memory_order_release);
    cache.reconfiguring = false;
  }

  void clear_unlocked() {
    for (auto& e : entries) {
      if (e.uuid) CFRelease(e.uuid);
    }
    entries.clear();
  }

  void refresh_unlocked() {
    // Consume the dirty flag before snapshotting displays so any
    // reconfiguration callback arriving mid-refresh stays pending.
    dirty.exchange(false, std::memory_order_acq_rel);
    clear_unlocked();
    CGDirectDisplayID displays[16];
    std::uint32_t count = 0;
    if (CGGetActiveDisplayList(16, displays, &count) != kCGErrorSuccess) {
      dirty.store(true, std::memory_order_release);
      return;
    }
    entries.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
      CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(displays[i]);
      if (!uuid) continue;
      CFStringRef name = CFUUIDCreateString(nullptr, uuid);
      CFRelease(uuid);
      if (name) entries.push_back({displays[i], name});
    }
  }

  void ensure_fresh_unlocked() {
    if (dirty.load(std::memory_order_acquire) || entries.empty()) refresh_unlocked();
  }
};

DisplayCache& display_cache() {
  static DisplayCache cache;
  return cache;
}

// The mask SLSCopySpacesForWindows takes: every kind of Space.
constexpr int kAllSpaces = 0x7;

}  // namespace

bool available() {
  return skylight().ok();
}

bool animating() {
  const SkyLight& sl = skylight();
  auto& cache = display_cache();
  if (cache.reconfiguring) return true;
  if (!sl.cid || !sl.display_animating) return false;
  std::lock_guard lock(cache.mu);
  cache.ensure_fresh_unlocked();
  for (const auto& e : cache.entries) {
    if (sl.display_animating(sl.cid, e.uuid)) return true;
  }
  return false;
}

std::uint64_t of_window(std::uint32_t window) {
  const SkyLight& sl = skylight();
  if (!sl.ok() || window == 0) return 0;
  std::int64_t id = window;
  CFNumberRef number = CFNumberCreate(nullptr, kCFNumberSInt64Type, &id);
  if (!number) return 0;
  CFArrayRef ids = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&number), 1, &kCFTypeArrayCallBacks);
  CFRelease(number);
  if (!ids) return 0;
  CFArrayRef spaces = sl.spaces_for_windows(sl.cid, kAllSpaces, ids);
  CFRelease(ids);
  if (!spaces) return 0;
  std::uint64_t space = 0;
  // A window on every Desktop is on more than one: not tied to any.
  if (CFArrayGetCount(spaces) == 1) {
    auto value = static_cast<CFNumberRef>(CFArrayGetValueAtIndex(spaces, 0));
    std::int64_t v = 0;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID() && CFNumberGetValue(value, kCFNumberSInt64Type, &v)) {
      space = static_cast<std::uint64_t>(v);
    }
  }
  CFRelease(spaces);
  return space;
}

std::uint64_t showing_on(std::uint32_t display) {
  const SkyLight& sl = skylight();
  if (!sl.ok()) return 0;
  auto& cache = display_cache();
  std::lock_guard lock(cache.mu);
  cache.ensure_fresh_unlocked();
  if (cache.entries.size() == 1 && cache.entries[0].id == display && sl.active_space) {
    if (std::uint64_t active = sl.active_space(sl.cid); active != 0) return active;
  }
  for (const auto& e : cache.entries) {
    if (e.id == display) return sl.display_current_space(sl.cid, e.uuid);
  }
  // Display not in cached list (e.g., called without a run loop after display change).
  cache.refresh_unlocked();
  for (const auto& e : cache.entries) {
    if (e.id == display) return sl.display_current_space(sl.cid, e.uuid);
  }
  return 0;
}

std::set<std::uint64_t> showing() {
  std::set<std::uint64_t> out;
  const SkyLight& sl = skylight();
  if (!sl.ok()) return out;
  auto& cache = display_cache();
  std::lock_guard lock(cache.mu);
  cache.ensure_fresh_unlocked();
  if (cache.entries.size() == 1 && sl.active_space) {
    if (std::uint64_t active = sl.active_space(sl.cid); active != 0) {
      out.insert(active);
      return out;
    }
  }
  for (const auto& e : cache.entries) {
    if (std::uint64_t space = sl.display_current_space(sl.cid, e.uuid)) out.insert(space);
  }
  return out;
}

bool exists(std::uint32_t window) {
  if (window == 0) return false;
  const SkyLight& sl = skylight();
  if (sl.cid != 0 && sl.window_owner) {
    int owner_cid = 0;
    return sl.window_owner(sl.cid, window, &owner_cid) == kCGErrorSuccess && owner_cid != 0;
  }
  // Fallback when SkyLight's SLSGetWindowOwner is unavailable:
  // CGWindowListCreateDescriptionFromArray takes window ids stored in the
  // array's pointer-sized slots, not CFNumbers.
  const void* id = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(window));
  CFArrayRef ids = CFArrayCreate(nullptr, &id, 1, nullptr);
  if (!ids) return false;
  CFArrayRef found = CGWindowListCreateDescriptionFromArray(ids);
  CFRelease(ids);
  if (!found) return false;
  bool present = CFArrayGetCount(found) > 0;
  CFRelease(found);
  return present;
}

}  // namespace ssg::platform::spaces
