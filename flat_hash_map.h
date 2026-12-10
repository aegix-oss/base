// Copyright 2017 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//     https://www.apache.org/licenses/LICENSE-2.0
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// Modified for base: adapted Swiss-table erase metadata policy; independent
// public API, allocator, storage and ownership implementation. See
// third_party/abseil/NOTICE and internal/flat_hash_map.h.
#ifndef BASE_FLAT_HASH_MAP_H_
#define BASE_FLAT_HASH_MAP_H_

#include <concepts>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

#include "base/internal/flat_hash_map.h"

namespace base::flat_hash_internal {
// Standard-library hash customization, followed by the table's integer mixer.
// Keep integral handles inexpensive even on libraries with a bytewise
// std::hash.
template <class Key>
struct DefaultHash {
  size_t operator()(const Key& key) const
      noexcept(std::is_integral_v<Key> || noexcept(std::hash<Key>{}(key))) {
    if constexpr (std::is_integral_v<Key> && sizeof(Key) <= sizeof(size_t)) {
      return static_cast<size_t>(key);
    } else {
      return std::hash<Key>{}(key);
    }
  }
};
template <class Char, class Traits>
struct StringHash {
  using is_transparent = void;
  size_t operator()(std::basic_string_view<Char, Traits> key) const noexcept {
    return std::hash<std::basic_string_view<Char, Traits>>{}(key);
  }
};
template <class C, class T, class A>
struct DefaultHash<std::basic_string<C, T, A>> : StringHash<C, T> {};
template <class C, class T>
struct DefaultHash<std::basic_string_view<C, T>> : StringHash<C, T> {};
template <class Hash, class Eq, class Key, class K>
concept TransparentKey =
    requires {
      typename Hash::is_transparent;
      typename Eq::is_transparent;
    } && std::is_invocable_r_v<size_t, const Hash&, const K&> &&
    std::is_invocable_r_v<bool, const Eq&, const Key&, const K&>;
}  // namespace base::flat_hash_internal

namespace base {
template <class Key,
          class T,
          class Hash = flat_hash_internal::DefaultHash<Key>,
          class Eq = std::equal_to<>,
          class Allocator = std::allocator<std::pair<const Key, T>>>
class flat_hash_map;

namespace flat_hash_internal {
// A detached node has a genuinely mutable key (no const_cast of a live const
// key). It is independent of Hash/Eq, so compatible maps can exchange nodes.
template <class Key, class T, class Allocator>
class MapNode {
  template <class, class, class, class, class>
  friend class ::base::flat_hash_map;
  using Pair = std::pair<Key, T>;
  using A =
      typename std::allocator_traits<Allocator>::template rebind_alloc<Pair>;
  using AT = std::allocator_traits<A>;
  std::optional<Allocator> allocator_;
  typename AT::pointer pointer_{};
  template <class V>
  MapNode(const Allocator& allocator, const Key& key, V&& value)
      : allocator_(allocator) {
    A a(allocator);
    pointer_ = AT::allocate(a, 1);
    try {
      AT::construct(a, std::to_address(pointer_), key, std::forward<V>(value));
    } catch (...) {
      AT::deallocate(a, pointer_, 1);
      pointer_ = {};
      throw;
    }
  }
  void Reset() noexcept {
    if (!empty()) {
      A a(*allocator_);
      AT::destroy(a, std::to_address(pointer_));
      AT::deallocate(a, pointer_, 1);
      pointer_ = {};
    }
    allocator_.reset();
  }

 public:
  using key_type = Key;
  using mapped_type = T;
  using allocator_type = Allocator;
  MapNode() = default;
  MapNode(const MapNode&) = delete;
  MapNode& operator=(const MapNode&) = delete;
  MapNode(MapNode&& other) noexcept(
      std::is_nothrow_move_constructible_v<Allocator>)
      : allocator_(std::move(other.allocator_)),
        pointer_(std::exchange(other.pointer_, {})) {}
  MapNode& operator=(MapNode&& other) noexcept(
      std::is_nothrow_move_constructible_v<Allocator>) {
    if (this != &other) {
      Reset();
      if (other.allocator_) {
        allocator_.emplace(std::move(*other.allocator_));
      }
      pointer_ = std::exchange(other.pointer_, {});
    }
    return *this;
  }
  ~MapNode() { Reset(); }
  bool empty() const noexcept { return pointer_ == typename AT::pointer{}; }
  explicit operator bool() const noexcept { return !empty(); }
  Key& key() const {
    assert(!empty());
    return std::to_address(pointer_)->first;
  }
  T& mapped() const {
    assert(!empty());
    return std::to_address(pointer_)->second;
  }
  Allocator get_allocator() const {
    assert(!empty());
    return *allocator_;
  }
  void swap(MapNode& other) noexcept(
      std::is_nothrow_move_constructible_v<Allocator>) {
    // Reconstruct nonassignable allocators, including polymorphic_allocator.
    if (this == &other) {
      return;
    }
    MapNode saved(std::move(other));
    other = std::move(*this);
    *this = std::move(saved);
  }
  friend void swap(MapNode& a, MapNode& b) noexcept(noexcept(a.swap(b))) {
    a.swap(b);
  }
};
}  // namespace flat_hash_internal

// Contiguous Swiss-style table. Public operations follow Abseil flat_hash_map;
// this is not a binary-compatible implementation or an absl::Hash replacement.
// Keys are copy constructible, values move constructible. Rehash invalidates
// all element references/iterators; erase only invalidates erased elements.
// Element iterators survive swap and storage-stealing moves. Iteration is
// O(capacity). Allocation/element construction failures leak no memory. If
// relocation throws, old keys remain searchable, but mapped values may have
// been moved from. Hash/Eq swap/assignment exceptions have no stronger
// guarantee than the policy objects.
template <class Key, class T, class Hash, class Eq, class Allocator>
class flat_hash_map {
  template <class, class, class, class, class>
  friend class flat_hash_map;
  static_assert(std::is_copy_constructible_v<Key>);
  static_assert(std::is_move_constructible_v<T>);
  using AT = std::allocator_traits<Allocator>;
  using Group = flat_hash_internal::Group;
  using Probe = flat_hash_internal::Probe;
  static constexpr size_t npos = std::numeric_limits<size_t>::max();

 public:
  using key_type = Key;
  using mapped_type = T;
  using value_type = std::pair<const Key, T>;
  using init_type = std::pair<Key, T>;
  using size_type = size_t;
  using difference_type = std::ptrdiff_t;
  using hasher = Hash;
  using key_equal = Eq;
  using allocator_type = Allocator;
  using reference = value_type&;
  using const_reference = const value_type&;
  using pointer = typename AT::pointer;
  using const_pointer = typename AT::const_pointer;
  static_assert(std::is_same_v<typename AT::value_type, value_type>);

  template <bool Const>
  class Iterator {
    friend class flat_hash_map;
    template <bool>
    friend class Iterator;
    using Slot = std::conditional_t<Const,
                                    const typename flat_hash_map::value_type,
                                    typename flat_hash_map::value_type>;
    Iterator(Slot* slots,
             const int8_t* ctrl,
             size_t index,
             size_t capacity,
             bool scan = false)
        : slots_(slots), ctrl_(ctrl), index_(index), capacity_(capacity) {
      if (scan) {
        Skip();
      }
    }
    void Skip() {
      while (index_ < capacity_ && ctrl_[index_] < 0) {
        ++index_;
      }
    }

   public:
    using iterator_category = std::forward_iterator_tag;
    using iterator_concept = std::forward_iterator_tag;
    using value_type = typename flat_hash_map::value_type;
    using difference_type = std::ptrdiff_t;
    using reference = std::conditional_t<Const, const value_type&, value_type&>;
    using pointer = std::conditional_t<Const, const value_type*, value_type*>;
    Iterator() = default;
    template <bool C = Const>
      requires C
    Iterator(const Iterator<false>& other)
        : slots_(other.slots_),
          ctrl_(other.ctrl_),
          index_(other.index_),
          capacity_(other.capacity_) {}
    reference operator*() const {
      assert(index_ < capacity_ && ctrl_[index_] >= 0);
      return slots_[index_];
    }
    pointer operator->() const { return std::addressof(**this); }
    Iterator& operator++() {
      ++index_;
      Skip();
      return *this;
    }
    Iterator operator++(int) {
      auto old = *this;
      ++*this;
      return old;
    }
    friend bool operator==(const Iterator&, const Iterator&) = default;

   private:
    Slot* slots_ = nullptr;
    const int8_t* ctrl_ = nullptr;
    size_t index_ = 0, capacity_ = 0;
  };
  using iterator = Iterator<false>;
  using const_iterator = Iterator<true>;
  using node_type = flat_hash_internal::MapNode<Key, T, Allocator>;
  struct insert_return_type {
    iterator position;
    bool inserted;
    node_type node;
  };

  flat_hash_map() = default;
  explicit flat_hash_map(const Allocator& allocator) : allocator_(allocator) {}
  explicit flat_hash_map(size_t count,
                         const Hash& hash = Hash(),
                         const Eq& eq = Eq(),
                         const Allocator& allocator = Allocator())
      : hash_(hash), eq_(eq), allocator_(allocator) {
    if (count) {
      Allocate(CapacityForSlots(count));
    }
  }
  flat_hash_map(size_t count, const Allocator& a)
      : flat_hash_map(count, Hash(), Eq(), a) {}
  flat_hash_map(size_t count, const Hash& h, const Allocator& a)
      : flat_hash_map(count, h, Eq(), a) {}
  template <std::input_iterator It>
  flat_hash_map(It first,
                It last,
                size_t count = 0,
                const Hash& h = Hash(),
                const Eq& e = Eq(),
                const Allocator& a = Allocator())
      : flat_hash_map(count, h, e, a) {
    insert(first, last);
  }
  template <std::input_iterator It>
  flat_hash_map(It first, It last, const Allocator& a)
      : flat_hash_map(first, last, 0, Hash(), Eq(), a) {}
  template <std::input_iterator It>
  flat_hash_map(It first, It last, size_t n, const Allocator& a)
      : flat_hash_map(first, last, n, Hash(), Eq(), a) {}
  template <std::input_iterator It>
  flat_hash_map(It first, It last, size_t n, const Hash& h, const Allocator& a)
      : flat_hash_map(first, last, n, h, Eq(), a) {}
  flat_hash_map(std::initializer_list<init_type> init,
                size_t n = 0,
                const Hash& h = Hash(),
                const Eq& e = Eq(),
                const Allocator& a = Allocator())
      : flat_hash_map(init.begin(), init.end(), n, h, e, a) {}
  flat_hash_map(std::initializer_list<init_type> init, const Allocator& a)
      : flat_hash_map(init, 0, Hash(), Eq(), a) {}
  flat_hash_map(std::initializer_list<init_type> init,
                size_t n,
                const Allocator& a)
      : flat_hash_map(init, n, Hash(), Eq(), a) {}
  flat_hash_map(std::initializer_list<init_type> init,
                size_t n,
                const Hash& h,
                const Allocator& a)
      : flat_hash_map(init, n, h, Eq(), a) {}
  flat_hash_map(const flat_hash_map& other)
    requires std::is_copy_constructible_v<T>
      : flat_hash_map(
            other,
            AT::select_on_container_copy_construction(other.allocator_)) {}
  flat_hash_map(const flat_hash_map& other, const Allocator& a)
    requires std::is_copy_constructible_v<T>
      : flat_hash_map(0, other.hash_, other.eq_, a) {
    reserve(other.size());
    insert(other.begin(), other.end());
  }
  flat_hash_map(flat_hash_map&& other) noexcept(
      std::is_nothrow_move_constructible_v<Hash> &&
      std::is_nothrow_move_constructible_v<Eq> &&
      std::is_nothrow_move_constructible_v<Allocator>)
      : hash_(std::move(other.hash_)),
        eq_(std::move(other.eq_)),
        allocator_(std::move(other.allocator_)) {
    TakeStorage(other);
  }
  flat_hash_map(flat_hash_map&& other, const Allocator& a)
      : flat_hash_map(0, other.hash_, other.eq_, a) {
    if (allocator_ == other.allocator_) {
      TakeStorage(other);
    } else {
      reserve(other.size());
      other.MoveEntries(*this);
      other.clear();
    }
  }
  flat_hash_map& operator=(const flat_hash_map& other)
    requires std::is_copy_constructible_v<T>
  {
    if (this == &other) {
      return *this;
    }
    if constexpr (AT::propagate_on_container_copy_assignment::value) {
      flat_hash_map next(other, other.allocator_);
      Release();
      allocator_ = other.allocator_;
      SwapContents(next);
    } else {
      flat_hash_map next(other, allocator_);
      SwapContents(next);
    }
    return *this;
  }
  flat_hash_map& operator=(flat_hash_map&& other) noexcept(
      (AT::propagate_on_container_move_assignment::value ||
       AT::is_always_equal::value) &&
      std::is_nothrow_move_assignable_v<Hash> &&
      std::is_nothrow_move_assignable_v<Eq> &&
      (!AT::propagate_on_container_move_assignment::value ||
       std::is_nothrow_move_assignable_v<Allocator>)) {
    if (this == &other) {
      return *this;
    }
    if constexpr (AT::propagate_on_container_move_assignment::value) {
      Release();
      allocator_ = std::move(other.allocator_);
    } else if (allocator_ == other.allocator_) {
      Release();
    } else {
      flat_hash_map next(std::move(other), allocator_);
      SwapContents(next);
      return *this;
    }
    hash_ = std::move(other.hash_);
    eq_ = std::move(other.eq_);
    TakeStorage(other);
    return *this;
  }
  flat_hash_map& operator=(std::initializer_list<init_type> init) {
    flat_hash_map next(init, 0, hash_, eq_, allocator_);
    SwapContents(next);
    return *this;
  }
  ~flat_hash_map() { Release(); }

  allocator_type get_allocator() const { return allocator_; }
  hasher hash_function() const { return hash_; }
  key_equal key_eq() const { return eq_; }
  size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t capacity() const noexcept { return capacity_; }
  size_t bucket_count() const noexcept { return capacity_; }
  size_t max_size() const noexcept {
    const size_t units = std::min<size_t>(
        AT::max_size(allocator_), std::numeric_limits<difference_type>::max());
    // Account for control bytes stored in the same allocation as the slots.
    for (size_t cap = std::bit_floor(units); cap >= Group::kWidth; cap /= 2) {
      const size_t bytes = cap + Group::kWidth;
      const size_t extra =
          bytes / sizeof(value_type) + (bytes % sizeof(value_type) != 0);
      if (extra <= units - cap) {
        return Limit(cap);
      }
    }
    return 0;
  }
  float load_factor() const noexcept {
    return capacity_ ? static_cast<float>(size_) / capacity_ : 0.f;
  }
  // Match Abseil's compatibility accessor; actual growth is bounded at 7/8.
  float max_load_factor() const noexcept { return 1.0f; }
  void max_load_factor(float) noexcept {}  // Abseil also ignores this setter.
  iterator begin() { return iterator(slots_, ctrl_, 0, capacity_, true); }
  iterator end() { return Iter(capacity_); }
  const_iterator begin() const {
    return const_iterator(slots_, ctrl_, 0, capacity_, true);
  }
  const_iterator end() const { return ConstIter(capacity_); }
  const_iterator cbegin() const { return begin(); }
  const_iterator cend() const { return end(); }

  iterator find(const Key& key) { return Iter(Find(key)); }
  const_iterator find(const Key& key) const { return ConstIter(Find(key)); }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  iterator find(const K& key) {
    return Iter(Find(key));
  }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  const_iterator find(const K& key) const {
    return ConstIter(Find(key));
  }
  bool contains(const Key& key) const { return Find(key) != capacity_; }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  bool contains(const K& key) const {
    return Find(key) != capacity_;
  }
  size_t count(const Key& key) const { return contains(key); }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  size_t count(const K& key) const {
    return contains(key);
  }
  std::pair<iterator, iterator> equal_range(const Key& key) {
    auto it = find(key);
    return {it, it == end() ? it : std::next(it)};
  }
  std::pair<const_iterator, const_iterator> equal_range(const Key& key) const {
    auto it = find(key);
    return {it, it == end() ? it : std::next(it)};
  }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  auto equal_range(const K& key) {
    auto it = find(key);
    return std::pair{it, it == end() ? it : std::next(it)};
  }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  auto equal_range(const K& key) const {
    auto it = find(key);
    return std::pair{it, it == end() ? it : std::next(it)};
  }
  T& at(const Key& key) { return At(key); }
  const T& at(const Key& key) const { return At(key); }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  T& at(const K& key) {
    return At(key);
  }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K>
  const T& at(const K& key) const {
    return At(key);
  }
  T& operator[](const Key& key) { return try_emplace(key).first->second; }
  T& operator[](Key&& key) { return try_emplace(std::move(key)).first->second; }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             std::is_constructible_v<Key, K&&>
  T& operator[](K&& key) {
    return try_emplace(std::forward<K>(key)).first->second;
  }

  template <class... Args>
  std::pair<iterator, bool> try_emplace(const Key& key, Args&&... args) {
    return TryEmplace(key, std::forward<Args>(args)...);
  }
  template <class... Args>
  std::pair<iterator, bool> try_emplace(Key&& key, Args&&... args) {
    return TryEmplace(std::move(key), std::forward<Args>(args)...);
  }
  template <class K, class... Args>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             std::is_constructible_v<Key, K&&>
  std::pair<iterator, bool> try_emplace(K&& key, Args&&... args) {
    return TryEmplace(std::forward<K>(key), std::forward<Args>(args)...);
  }
  template <class... Args>
  iterator try_emplace(const_iterator, const Key& key, Args&&... args) {
    return try_emplace(key, std::forward<Args>(args)...).first;
  }
  template <class... Args>
  iterator try_emplace(const_iterator, Key&& key, Args&&... args) {
    return try_emplace(std::move(key), std::forward<Args>(args)...).first;
  }
  template <class K, class... Args>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             std::is_constructible_v<Key, K&&>
  iterator try_emplace(const_iterator, K&& key, Args&&... args) {
    return TryEmplace(std::forward<K>(key), std::forward<Args>(args)...).first;
  }

  template <class K, class V>
    requires std::is_constructible_v<Key, K&&> &&
             std::is_constructible_v<T, V&&>
  BASE_DETAIL_HASH_INLINE std::pair<iterator, bool> emplace(K&& key,
                                                            V&& value) {
    if constexpr (std::is_same_v<std::remove_cvref_t<K>, Key> ||
                  flat_hash_internal::TransparentKey<Hash, Eq, Key, K>) {
      return TryEmplace(std::forward<K>(key), std::forward<V>(value));
    } else {
      return TryEmplace(Key(std::forward<K>(key)), std::forward<V>(value));
    }
  }
  template <class P>
    requires std::is_constructible_v<init_type, P&&>
  std::pair<iterator, bool> emplace(P&& p) {
    if constexpr (requires {
                    p.first;
                    p.second;
                  }) {
      return emplace(std::forward<P>(p).first, std::forward<P>(p).second);
    } else {
      init_type value(std::forward<P>(p));
      return emplace(std::move(value));
    }
  }
  std::pair<iterator, bool> emplace()
    requires std::is_default_constructible_v<Key> &&
             std::is_default_constructible_v<T>
  {
    return TryEmplace(Key{});
  }
  template <class... KArgs, class... VArgs>
  std::pair<iterator, bool> emplace(std::piecewise_construct_t,
                                    std::tuple<KArgs...> k,
                                    std::tuple<VArgs...> v) {
    Key key = std::make_from_tuple<Key>(std::move(k));
    return std::apply(
        [&](auto&&... args) {
          return TryEmplace(std::move(key),
                            std::forward<decltype(args)>(args)...);
        },
        std::move(v));
  }
  template <class... Args>
  iterator emplace_hint(const_iterator, Args&&... args) {
    return emplace(std::forward<Args>(args)...).first;
  }
  std::pair<iterator, bool> insert(const init_type& p) { return emplace(p); }
  std::pair<iterator, bool> insert(init_type&& p) {
    return emplace(std::move(p));
  }
  template <class P>
    requires std::is_constructible_v<init_type, P&&>
  std::pair<iterator, bool> insert(P&& p) {
    return emplace(std::forward<P>(p));
  }
  iterator insert(const_iterator, const init_type& p) {
    return insert(p).first;
  }
  iterator insert(const_iterator, init_type&& p) {
    return insert(std::move(p)).first;
  }
  template <class P>
    requires std::is_constructible_v<init_type, P&&>
  iterator insert(const_iterator, P&& p) {
    return insert(std::forward<P>(p)).first;
  }
  template <std::input_iterator It>
  void insert(It first, It last) {
    for (; first != last; ++first) {
      insert(*first);
    }
  }
  void insert(std::initializer_list<init_type> init) {
    insert(init.begin(), init.end());
  }
  template <class V>
  std::pair<iterator, bool> insert_or_assign(const Key& key, V&& value) {
    return InsertOrAssign(key, std::forward<V>(value));
  }
  template <class V>
  std::pair<iterator, bool> insert_or_assign(Key&& key, V&& value) {
    return InsertOrAssign(std::move(key), std::forward<V>(value));
  }
  template <class K, class V>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             std::is_constructible_v<Key, K&&>
  std::pair<iterator, bool> insert_or_assign(K&& key, V&& value) {
    return InsertOrAssign(std::forward<K>(key), std::forward<V>(value));
  }
  template <class V>
  iterator insert_or_assign(const_iterator, const Key& key, V&& value) {
    return insert_or_assign(key, std::forward<V>(value)).first;
  }
  template <class V>
  iterator insert_or_assign(const_iterator, Key&& key, V&& value) {
    return insert_or_assign(std::move(key), std::forward<V>(value)).first;
  }
  template <class K, class V>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             std::is_constructible_v<Key, K&&>
  iterator insert_or_assign(const_iterator, K&& key, V&& value) {
    return InsertOrAssign(std::forward<K>(key), std::forward<V>(value)).first;
  }

  size_t erase(const Key& key) { return EraseKey(key); }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             (!std::is_convertible_v<K, const_iterator>)
  size_t erase(const K& key) {
    return EraseKey(key);
  }
  void erase(iterator it) { erase(const_iterator(it)); }
  void erase(const_iterator it) {
    assert(it.slots_ == slots_ && it.index_ < capacity_ &&
           ctrl_[it.index_] >= 0);
    const size_t i = it.index_;
    auto after = Group(ctrl_ + i).Empty();
    auto before =
        Group(ctrl_ + ((i - Group::kWidth) & (capacity_ - 1))).Empty();
    const bool was_never_full =
        after && before &&
        Group::First(after) + Group::kWidth - 1 - Group::Last(before) <
            Group::kWidth;
    AT::destroy(allocator_, slots_ + i);
    SetCtrl(i, was_never_full ? flat_hash_internal::kEmpty
                              : flat_hash_internal::kDeleted);
    --size_;
    if (was_never_full) {
      --used_;
    }
  }
  iterator erase(const_iterator first, const_iterator last) {
    assert(first.slots_ == slots_ && last.slots_ == slots_);
    while (first != last) {
      erase(first++);
    }
    if (!size_) {
      ResetCtrl();
    }
    return Iter(last.index_);
  }
  void clear() noexcept {
    for (size_t i = 0; i < capacity_; ++i) {
      if (ctrl_[i] >= 0) {
        AT::destroy(allocator_, slots_ + i);
      }
    }
    size_ = 0;
    ResetCtrl();
  }
  void reserve(size_t count) {
    if (count <= size_ + Limit(capacity_) - used_) {
      return;
    }
    Rebuild(std::max(capacity_, CapacityForElements(count)));
  }
  void rehash(size_t count) {
    if (!count && !size_) {
      Release();
      return;
    }
    const auto cap =
        std::max(CapacityForSlots(count), CapacityForElements(size_));
    if (count == 0 || cap != capacity_) {
      Rebuild(cap);
    }
  }
  void swap(flat_hash_map& other) noexcept(
      std::is_nothrow_swappable_v<Hash> && std::is_nothrow_swappable_v<Eq> &&
      (!AT::propagate_on_container_swap::value ||
       std::is_nothrow_swappable_v<Allocator>)) {
    using std::swap;
    if constexpr (AT::propagate_on_container_swap::value) {
      swap(allocator_, other.allocator_);
    } else {
      assert(allocator_ == other.allocator_);
    }
    SwapContents(other);
  }
  friend void swap(flat_hash_map& a,
                   flat_hash_map& b) noexcept(noexcept(a.swap(b))) {
    a.swap(b);
  }

  node_type extract(const_iterator it) {
    assert(it.slots_ == slots_ && it.index_ < capacity_);
    node_type node(allocator_, slots_[it.index_].first,
                   std::move_if_noexcept(slots_[it.index_].second));
    erase(it);
    return node;
  }
  node_type extract(iterator it) { return extract(const_iterator(it)); }
  node_type extract(const Key& key) {
    auto it = find(key);
    return it == end() ? node_type{} : extract(it);
  }
  template <class K>
    requires flat_hash_internal::TransparentKey<Hash, Eq, Key, K> &&
             (!std::is_convertible_v<K, const_iterator>)
  node_type extract(const K& key) {
    auto it = find(key);
    return it == end() ? node_type{} : extract(it);
  }
  insert_return_type insert(node_type&& node) {
    if (!node) {
      return {end(), false, {}};
    }
    assert(allocator_ == node.get_allocator());
    auto result = TryEmplace(std::move(node.key()), std::move(node.mapped()));
    if (result.second) {
      node.Reset();
    }
    return {result.first, result.second, std::move(node)};
  }
  iterator insert(const_iterator, node_type&& node) {
    if (!node) {
      return end();
    }
    assert(allocator_ == node.get_allocator());
    auto result = TryEmplace(std::move(node.key()), std::move(node.mapped()));
    if (result.second) {
      node.Reset();
    }
    return result.first;
  }
  template <class H, class E>
  void merge(flat_hash_map<Key, T, H, E, Allocator>& source) {
    if (static_cast<void*>(this) == static_cast<void*>(&source)) {
      return;
    }
    assert(allocator_ == source.get_allocator());
    for (auto it = source.begin(); it != source.end();) {
      auto current = it++;
      if (try_emplace(current->first, std::move(current->second)).second) {
        source.erase(current);
      }
    }
  }
  template <class H, class E>
  void merge(flat_hash_map<Key, T, H, E, Allocator>&& source) {
    merge(source);
  }
  friend bool operator==(const flat_hash_map& a, const flat_hash_map& b) {
    if (a.size() != b.size()) {
      return false;
    }
    for (const auto& item : a) {
      auto it = b.find(item.first);
      if (it == b.end() || !(*it == item)) {
        return false;
      }
    }
    return true;
  }

 private:
  iterator Iter(size_t i) { return iterator(slots_, ctrl_, i, capacity_); }
  const_iterator ConstIter(size_t i) const {
    return const_iterator(slots_, ctrl_, i, capacity_);
  }
  template <class K>
  T& At(const K& key) {
    auto it = find(key);
    if (it == end()) {
      throw std::out_of_range("flat_hash_map::at");
    }
    return it->second;
  }
  template <class K>
  const T& At(const K& key) const {
    auto it = find(key);
    if (it == end()) {
      throw std::out_of_range("flat_hash_map::at");
    }
    return it->second;
  }
  template <class K>
  size_t EraseKey(const K& key) {
    auto it = find(key);
    if (it == end()) {
      return 0;
    }
    erase(it);
    return 1;
  }
  template <class K, class V>
  std::pair<iterator, bool> InsertOrAssign(K&& key, V&& value) {
    auto result = TryEmplace(std::forward<K>(key), std::forward<V>(value));
    if (!result.second) {
      result.first->second = std::forward<V>(value);
    }
    return result;
  }
  template <class K, class... Args>
  BASE_DETAIL_HASH_INLINE std::pair<iterator, bool> TryEmplace(K&& key,
                                                               Args&&... args) {
    const auto hash = HashKey(key);
    if (capacity_) {
      auto [i, found] = Locate(key, hash);
      if (found) {
        return {Iter(i), false};
      }
      if (ctrl_[i] == flat_hash_internal::kDeleted ||
          used_ < Limit(capacity_)) {
        Construct(i, hash, std::forward<K>(key), std::forward<Args>(args)...);
        return {Iter(i), true};
      }
    }
    return GrowAndEmplace(hash, std::forward<K>(key),
                          std::forward<Args>(args)...);
  }
  template <class K, class... Args>
  std::pair<iterator, bool> GrowAndEmplace(uint64_t hash,
                                           K&& key,
                                           Args&&... args) {
    const size_t cap = !capacity_                 ? Group::kWidth
                       : size_ < Limit(capacity_) ? capacity_
                                                  : Double(capacity_);
    flat_hash_map next(0, hash_, eq_, allocator_);
    next.Allocate(cap);
    const auto i = next.EmptySlot(hash);
    // Arguments may point into old slots: construct the new entry first.
    next.Construct(i, hash, std::forward<K>(key), std::forward<Args>(args)...);
    MoveEntries(next);
    SwapStorage(next);
    return {Iter(i), true};
  }
  template <class K>
  uint64_t HashKey(const K& key) const {
    return flat_hash_internal::Mix(static_cast<uint64_t>(hash_(key)));
  }
  static size_t Limit(size_t cap) { return cap - cap / 8; }
  static size_t Double(size_t cap) {
    if (cap > std::numeric_limits<size_t>::max() / 2) {
      throw std::length_error("flat_hash_map capacity overflow");
    }
    return cap * 2;
  }
  static size_t CapacityForSlots(size_t count) {
    if (!count) {
      return 0;
    }
    size_t cap = Group::kWidth;
    while (cap < count) {
      cap = Double(cap);
    }
    return cap;
  }
  size_t CapacityForElements(size_t count) const {
    if (count > max_size()) {
      throw std::length_error("flat_hash_map capacity overflow");
    }
    size_t cap = count ? Group::kWidth : 0;
    while (count > Limit(cap)) {
      cap = Double(cap);
    }
    return cap;
  }
  static size_t AllocationUnits(size_t cap) {
    constexpr size_t max = std::numeric_limits<size_t>::max();
    if (cap > max - Group::kWidth - sizeof(value_type)) {
      throw std::length_error("flat_hash_map capacity overflow");
    }
    const size_t extra =
        (cap + Group::kWidth + sizeof(value_type) - 1) / sizeof(value_type);
    if (cap > max - extra) {
      throw std::length_error("flat_hash_map capacity overflow");
    }
    return cap + extra;
  }
  void Allocate(size_t cap) {
    const size_t units = AllocationUnits(cap);
    if (units > AT::max_size(allocator_)) {
      throw std::length_error("flat_hash_map capacity overflow");
    }
    storage_ = AT::allocate(allocator_, units);
    slots_ = std::to_address(storage_);
    ctrl_ = reinterpret_cast<int8_t*>(slots_ + cap);
    capacity_ = cap;
    ResetCtrl();
  }
  void Release() noexcept {
    clear();
    if (slots_) {
      AT::deallocate(allocator_, storage_, AllocationUnits(capacity_));
    }
    storage_ = {};
    slots_ = nullptr;
    ctrl_ = nullptr;
    capacity_ = 0;
  }
  void ResetCtrl() noexcept {
    if (capacity_) {
      std::fill_n(ctrl_, capacity_ + Group::kWidth, flat_hash_internal::kEmpty);
    }
    used_ = 0;
  }
  void SetCtrl(size_t i, int8_t value) {
    ctrl_[i] = value;
    if (i < Group::kWidth) {
      ctrl_[capacity_ + i] = value;
    }
  }
  template <class K>
  BASE_DETAIL_HASH_INLINE size_t Find(const K& key) const {
    if (!size_) {
      return capacity_;
    }
    const auto hash = HashKey(key);
    Probe probe(static_cast<size_t>(hash >> 7), capacity_ - 1);
    for (;;) {
      Group group(ctrl_ + probe.offset());
      auto matches = group.Match(static_cast<int8_t>(hash & 0x7f));
      while (matches) {
        const auto i = probe.offset(Group::First(matches));
        if (eq_(slots_[i].first, key)) {
          return i;
        }
        matches &= matches - 1;
      }
      if (group.Empty()) {
        return capacity_;
      }
      probe.next();
    }
  }
  template <class K>
  std::pair<size_t, bool> Locate(const K& key, uint64_t hash) const {
    Probe probe(static_cast<size_t>(hash >> 7), capacity_ - 1);
    size_t available = npos;
    for (;;) {
      Group group(ctrl_ + probe.offset());
      auto matches = group.Match(static_cast<int8_t>(hash & 0x7f));
      while (matches) {
        const auto i = probe.offset(Group::First(matches));
        if (eq_(slots_[i].first, key)) {
          return {i, true};
        }
        matches &= matches - 1;
      }
      const auto free = group.NonFull();
      if (available == npos && free) {
        available = probe.offset(Group::First(free));
      }
      if (group.Empty()) {
        return {available, false};
      }
      probe.next();
    }
  }
  size_t EmptySlot(uint64_t hash) const {
    Probe probe(static_cast<size_t>(hash >> 7), capacity_ - 1);
    for (;;) {
      auto free = Group(ctrl_ + probe.offset()).NonFull();
      if (free) {
        return probe.offset(Group::First(free));
      }
      probe.next();
    }
  }
  template <class K, class... Args>
  void Construct(size_t i, uint64_t hash, K&& key, Args&&... args) {
    AT::construct(allocator_, slots_ + i, std::piecewise_construct,
                  std::forward_as_tuple(std::forward<K>(key)),
                  std::forward_as_tuple(std::forward<Args>(args)...));
    if (ctrl_[i] == flat_hash_internal::kEmpty) {
      ++used_;
    }
    SetCtrl(i, static_cast<int8_t>(hash & 0x7f));
    ++size_;
  }
  void MoveEntries(flat_hash_map& next) {
    for (size_t i = 0; i < capacity_; ++i) {
      if (ctrl_[i] < 0) {
        continue;
      }
      const auto hash = next.HashKey(slots_[i].first);
      next.Construct(next.EmptySlot(hash), hash, slots_[i].first,
                     std::move_if_noexcept(slots_[i].second));
    }
  }
  void Rebuild(size_t cap) {
    flat_hash_map next(0, hash_, eq_, allocator_);
    next.Allocate(cap);
    MoveEntries(next);
    SwapStorage(next);
  }
  void TakeStorage(flat_hash_map& other) noexcept {
    assert(!slots_);
    SwapStorage(other);
  }
  void SwapStorage(flat_hash_map& other) noexcept {
    using std::swap;
    swap(storage_, other.storage_);
    swap(slots_, other.slots_);
    swap(ctrl_, other.ctrl_);
    swap(capacity_, other.capacity_);
    swap(size_, other.size_);
    swap(used_, other.used_);
  }
  void SwapContents(flat_hash_map& other) noexcept(
      std::is_nothrow_swappable_v<Hash> && std::is_nothrow_swappable_v<Eq>) {
    using std::swap;
    swap(hash_, other.hash_);
    swap(eq_, other.eq_);
    SwapStorage(other);
  }
  [[no_unique_address]] Hash hash_{};
  [[no_unique_address]] Eq eq_{};
  [[no_unique_address]] Allocator allocator_{};
  pointer storage_{};
  value_type* slots_ = nullptr;
  int8_t* ctrl_ = nullptr;
  size_t capacity_ = 0, size_ = 0, used_ = 0;
};

template <class K, class V, class H, class E, class A, class Pred>
size_t erase_if(flat_hash_map<K, V, H, E, A>& map, Pred pred) {
  const auto before = map.size();
  for (auto it = map.begin(); it != map.end();) {
    if (pred(*it)) {
      map.erase(it++);
    } else {
      ++it;
    }
  }
  return before - map.size();
}
template <std::input_iterator It,
          class K = std::remove_const_t<
              typename std::iterator_traits<It>::value_type::first_type>,
          class V = typename std::iterator_traits<It>::value_type::second_type,
          class H = flat_hash_internal::DefaultHash<K>,
          class E = std::equal_to<>,
          class A = std::allocator<std::pair<const K, V>>>
flat_hash_map(It, It, size_t = 0, H = H(), E = E(), A = A())
    -> flat_hash_map<K, V, H, E, A>;
template <class K,
          class V,
          class H = flat_hash_internal::DefaultHash<K>,
          class E = std::equal_to<>,
          class A = std::allocator<std::pair<const K, V>>>
flat_hash_map(std::initializer_list<std::pair<K, V>>,
              size_t = 0,
              H = H(),
              E = E(),
              A = A()) -> flat_hash_map<K, V, H, E, A>;
}  // namespace base
#undef BASE_DETAIL_HASH_SSE2
#undef BASE_DETAIL_HASH_NEON
#undef BASE_DETAIL_HASH_INLINE
#endif  // BASE_FLAT_HASH_MAP_H_
