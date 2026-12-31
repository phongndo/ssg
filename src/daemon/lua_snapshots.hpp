#pragma once

#include <memory>
#include <mutex>

#include "config/config.hpp"

namespace ssg {

// Each reducer event shares one snapshot among its Lua callbacks. Jobs on
// the serial queue own it until they finish; a stalled job limits how many
// later events can retain window copies and past store versions.
class LuaSnapshots {
 public:
  static constexpr std::size_t capacity = 16;

  // Called on the main thread. Only copy the world once a slot is available.
  template <class ReadWorld>
  std::shared_ptr<const config::World> capture(ReadWorld read_world) {
    std::unique_ptr<config::World> buffer;
    {
      std::lock_guard lock(pool_->mutex);
      if (pool_->active == capacity) return {};
      buffer = std::move(pool_->spare);
      if (!buffer) buffer = std::make_unique<config::World>();
      ++pool_->active;
    }

    // The last hook may release its copy on a different thread. Keep one
    // spare, never a whole queue's worth. Copy and free outside the lock.
    std::shared_ptr<config::World> world(buffer.release(), [pool = pool_](config::World* w) {
      std::unique_ptr<config::World> released(w);
      // The spare can reuse window buffers, but should never pin old store values.
      released->store = {};
      std::lock_guard lock(pool->mutex);
      --pool->active;
      if (!pool->spare) pool->spare = std::move(released);
    });
    read_world(*world);
    return world;
  }

 private:
  struct Pool {
    std::mutex mutex;
    std::size_t active = 0;
    std::unique_ptr<config::World> spare;
  };
  std::shared_ptr<Pool> pool_ = std::make_shared<Pool>();
};

}  // namespace ssg
