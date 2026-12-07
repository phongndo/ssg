#include "platform/spaces.hpp"

#include <ApplicationServices/ApplicationServices.h>
#include <dlfcn.h>

namespace ssg::platform::spaces {
namespace {

using MainConnection = int (*)();
using SpacesForWindows = CFArrayRef (*)(int connection, int mask, CFArrayRef windows);
using DisplayCurrentSpace = std::uint64_t (*)(int connection, CFStringRef display);

struct SkyLight {
  MainConnection connection = nullptr;
  SpacesForWindows spaces_for_windows = nullptr;
  DisplayCurrentSpace display_current_space = nullptr;

  bool ok() const { return connection && spaces_for_windows && display_current_space; }
};

const SkyLight& skylight() {
  static const SkyLight fns = [] {
    SkyLight s;
    void* lib = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    if (!lib) return s;
    s.connection = reinterpret_cast<MainConnection>(dlsym(lib, "SLSMainConnectionID"));
    s.spaces_for_windows = reinterpret_cast<SpacesForWindows>(dlsym(lib, "SLSCopySpacesForWindows"));
    s.display_current_space = reinterpret_cast<DisplayCurrentSpace>(dlsym(lib, "SLSManagedDisplayGetCurrentSpace"));
    return s;
  }();
  return fns;
}

// The mask SLSCopySpacesForWindows takes: every kind of Space.
constexpr int kAllSpaces = 0x7;

}  // namespace

bool available() {
  return skylight().ok();
}

std::uint64_t of_window(std::uint32_t window) {
  const SkyLight& sl = skylight();
  if (!sl.ok() || window == 0) return 0;
  std::int64_t id = window;
  CFNumberRef number = CFNumberCreate(nullptr, kCFNumberSInt64Type, &id);
  CFArrayRef ids = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&number), 1, &kCFTypeArrayCallBacks);
  CFRelease(number);
  CFArrayRef spaces = sl.spaces_for_windows(sl.connection(), kAllSpaces, ids);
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
  CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(display);
  if (!uuid) return 0;
  CFStringRef name = CFUUIDCreateString(nullptr, uuid);
  CFRelease(uuid);
  if (!name) return 0;
  std::uint64_t space = sl.display_current_space(sl.connection(), name);
  CFRelease(name);
  return space;
}

std::set<std::uint64_t> showing() {
  std::set<std::uint64_t> out;
  CGDirectDisplayID displays[16];
  std::uint32_t count = 0;
  if (CGGetActiveDisplayList(16, displays, &count) != kCGErrorSuccess) return out;
  for (std::uint32_t i = 0; i < count; ++i) {
    if (std::uint64_t space = showing_on(displays[i])) out.insert(space);
  }
  return out;
}

bool exists(std::uint32_t window) {
  // CGWindowListCreateDescriptionFromArray takes window ids stored in the
  // array's pointer-sized slots, not CFNumbers.
  const void* id = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(window));
  CFArrayRef ids = CFArrayCreate(nullptr, &id, 1, nullptr);
  if (!ids) return false;
  CFArrayRef found = CGWindowListCreateDescriptionFromArray(ids);
  CFRelease(ids);
  if (!found) return false;
  bool exists = CFArrayGetCount(found) > 0;
  CFRelease(found);
  return exists;
}

}  // namespace ssg::platform::spaces
