#pragma once

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include "core/flat_map.hpp"

namespace ssg {

// Snapshotting the Lua store retains one immutable version. A write copies
// the small index (at most kMaxStoreKeys entries) and shares the unchanged
// values, which can each be hundreds of KiB. Readers may outlive the daemon.
class StringStore {
 public:
  std::size_t size() const { return entries_ ? entries_->size() : 0; }
  bool empty() const { return size() == 0; }
  // References into this version last until the next write or assignment.
  const std::string* get(const std::string& key) const {
    if (!entries_) return nullptr;
    auto it = entries_->find(key);
    return it == entries_->end() ? nullptr : it->second.get();
  }
  bool contains(const std::string& key) const { return get(key) != nullptr; }
  const std::string& at(const std::string& key) const {
    if (auto* value = get(key)) return *value;
    throw std::out_of_range("StringStore::at");
  }

  void set(const std::string& key, const std::string& value) {
    if (const auto* old = get(key); old && *old == value) return;
    auto next = entries_ ? std::make_shared<Index>(*entries_) : std::make_shared<Index>();
    (*next)[key] = std::make_shared<const std::string>(value);
    entries_ = std::move(next);
  }
  void erase(const std::string& key) {
    if (!contains(key)) return;
    auto next = std::make_shared<Index>(*entries_);
    next->erase(key);
    entries_ = std::move(next);
  }

 private:
  using Index = FlatMap<std::string, std::shared_ptr<const std::string>>;
  std::shared_ptr<const Index> entries_;
};

}  // namespace ssg
