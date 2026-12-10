#pragma once

// Contiguous sorted vector map for small integer-keyed maps (such as window
// homes). Cache-friendly iteration and O(1) copy without per-node heap churn.

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ssg {

template <class K, class V>
class FlatMap {
 public:
  using value_type = std::pair<K, V>;
  using storage_type = std::vector<value_type>;
  using iterator = typename storage_type::iterator;
  using const_iterator = typename storage_type::const_iterator;

  FlatMap() = default;
  FlatMap(std::initializer_list<value_type> init) : data_(init) {
    std::ranges::sort(data_, {}, &value_type::first);
    auto dup = std::ranges::unique(data_, {}, &value_type::first);
    data_.erase(dup.begin(), dup.end());
  }

  iterator begin() noexcept { return data_.begin(); }
  iterator end() noexcept { return data_.end(); }
  const_iterator begin() const noexcept { return data_.begin(); }
  const_iterator end() const noexcept { return data_.end(); }

  bool empty() const noexcept { return data_.empty(); }
  std::size_t size() const noexcept { return data_.size(); }
  const value_type* data() const noexcept { return data_.data(); }
  void clear() noexcept { data_.clear(); }
  void reserve(std::size_t n) { data_.reserve(n); }

  iterator find(const K& key) {
    auto it = lower_bound(key);
    return (it != data_.end() && it->first == key) ? it : data_.end();
  }
  const_iterator find(const K& key) const {
    auto it = lower_bound(key);
    return (it != data_.end() && it->first == key) ? it : data_.end();
  }
  bool contains(const K& key) const { return find(key) != data_.end(); }

  V& at(const K& key) {
    auto it = find(key);
    if (it == data_.end()) throw std::out_of_range("FlatMap::at");
    return it->second;
  }
  const V& at(const K& key) const {
    auto it = find(key);
    if (it == data_.end()) throw std::out_of_range("FlatMap::at");
    return it->second;
  }

  V& operator[](const K& key) {
    auto it = lower_bound(key);
    if (it == data_.end() || it->first != key) it = data_.emplace(it, key, V{});
    return it->second;
  }

  template <class... Args>
  std::pair<iterator, bool> try_emplace(const K& key, Args&&... args) {
    auto it = lower_bound(key);
    if (it != data_.end() && it->first == key) return {it, false};
    it = data_.emplace(it, key, V(std::forward<Args>(args)...));
    return {it, true};
  }

  template <class... Args>
  std::pair<iterator, bool> emplace(const K& key, Args&&... args) {
    return try_emplace(key, std::forward<Args>(args)...);
  }

  std::size_t erase(const K& key) {
    auto it = find(key);
    if (it == data_.end()) return 0;
    data_.erase(it);
    return 1;
  }

  iterator erase(const_iterator it) { return data_.erase(it); }

  template <class Pred>
  std::size_t erase_if(Pred&& pred) {
    return std::erase_if(data_, std::forward<Pred>(pred));
  }

  friend bool operator==(const FlatMap&, const FlatMap&) = default;

 private:
  iterator lower_bound(const K& key) { return std::ranges::lower_bound(data_, key, {}, &value_type::first); }
  const_iterator lower_bound(const K& key) const {
    return std::ranges::lower_bound(data_, key, {}, &value_type::first);
  }

  storage_type data_;
};

template <class K>
class FlatSet {
 public:
  using storage_type = std::vector<K>;
  using iterator = typename storage_type::iterator;
  using const_iterator = typename storage_type::const_iterator;

  FlatSet() = default;
  FlatSet(std::initializer_list<K> init) : data_(init) {
    std::ranges::sort(data_);
    auto dup = std::ranges::unique(data_);
    data_.erase(dup.begin(), dup.end());
  }

  iterator begin() noexcept { return data_.begin(); }
  iterator end() noexcept { return data_.end(); }
  const_iterator begin() const noexcept { return data_.begin(); }
  const_iterator end() const noexcept { return data_.end(); }

  bool empty() const noexcept { return data_.empty(); }
  std::size_t size() const noexcept { return data_.size(); }
  void clear() noexcept { data_.clear(); }
  void reserve(std::size_t n) { data_.reserve(n); }

  const_iterator find(const K& key) const {
    auto it = std::ranges::lower_bound(data_, key);
    return (it != data_.end() && *it == key) ? it : data_.end();
  }
  bool contains(const K& key) const { return find(key) != data_.end(); }

  std::pair<iterator, bool> insert(const K& key) {
    auto it = std::ranges::lower_bound(data_, key);
    if (it != data_.end() && *it == key) return {it, false};
    it = data_.insert(it, key);
    return {it, true};
  }

  std::size_t erase(const K& key) {
    auto it = std::ranges::lower_bound(data_, key);
    if (it == data_.end() || *it != key) return 0;
    data_.erase(it);
    return 1;
  }

  friend bool operator==(const FlatSet&, const FlatSet&) = default;

 private:
  storage_type data_;
};

}  // namespace ssg
