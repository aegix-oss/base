#ifndef BASE_MAP_TEST_HEADER
#define BASE_MAP_TEST_HEADER "base/flat_hash_map.h"
#define BASE_MAP_TEST_NAMESPACE base
#endif
#include BASE_MAP_TEST_HEADER

#include <array>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <memory_resource>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>

namespace maps = BASE_MAP_TEST_NAMESPACE;
#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

struct TextHash {
  using is_transparent = void;
  size_t salt = 0;
  size_t operator()(std::string_view s) const noexcept {
    size_t hash = salt;
    for (unsigned char c : s) {
      hash = hash * 131 + std::tolower(c);
    }
    return hash;
  }
};
struct TextEqual {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept {
    if (a.size() != b.size()) {
      return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i]))) {
        return false;
      }
    }
    return true;
  }
};
struct Constructed {
  static inline int constructions = 0;
  int value;
  explicit Constructed(int a, int b) : value(a + b) { ++constructions; }
  Constructed(Constructed&&) noexcept = default;
};

void CommonApi() {
  std::array pairs{std::pair{1, 2}, std::pair{3, 4}};
#if defined(BASE_MAP_TEST_ABSEIL)
  maps::flat_hash_map<int, int> deduced(pairs.begin(), pairs.end());
  maps::flat_hash_map<int, int> listed{std::pair{1, 2}, std::pair{3, 4}};
#else
  maps::flat_hash_map deduced(pairs.begin(), pairs.end());
  maps::flat_hash_map listed{std::pair{1, 2}, std::pair{3, 4}};
#endif
  CHECK(deduced == listed && deduced.at(1) == 2);
  using Map = maps::flat_hash_map<std::string, int>;
  static_assert(std::is_same_v<typename Map::value_type,
                               std::pair<const std::string, int>>);
  static_assert(std::forward_iterator<typename Map::iterator>);
  Map map{{"one", 1}, {"two", 2}};
  map.insert({"three", 3});
  map.insert(map.cend(), {"four", 4});
  map.insert({{"five", 5}, {"six", 6}});
  map.emplace(std::pair<std::string, int>{"seven", 7});
  Map::value_type eight{"eight", 8};
  map.insert(eight);
  map.insert(std::move(eight));
  map.emplace_hint(map.begin(), "nine", 9);
  CHECK(map.size() == 9 && map.at(std::string_view("two")) == 2);
  CHECK(map.contains(std::string_view("seven")) && map.count("missing") == 0);
  const auto& constant = map;
  CHECK(constant.at("three") == 3 &&
        constant.find(std::string_view("four")) != constant.cend());
  auto [first, last] = map.equal_range("five");
  CHECK(first->second == 5 && std::next(first) == last);
  auto missing = constant.equal_range(std::string_view("missing"));
  CHECK(missing.first == constant.end() && missing.second == constant.end());
  try {
    (void)map.at("absent");
    CHECK(false);
  } catch (const std::out_of_range&) {
  }
  CHECK(map["ten"] == 0);
  map[std::string_view("ten")] = 10;
  CHECK(!map.insert_or_assign("ten", 11).second && map.at("ten") == 11);
  CHECK(map.insert_or_assign(map.cend(), std::string_view("eleven"), 11)
            ->second == 11);
  CHECK(map.try_emplace(map.cend(), std::string_view("twelve"), 12)->second ==
        12);
  map.try_emplace(map.cend(), std::string("thirteen"), 13);
  CHECK(map.find("thirteen") == constant.find("thirteen"));
  CHECK(map.find("thirteen") != constant.end());
  Map copy(map), range(map.begin(), map.end());
  CHECK(copy == map && range == map);
  copy.clear();
  copy = map;
  CHECK(copy == map);
  copy = {{"replacement", 42}};
  CHECK(copy.size() == 1 && copy.at("replacement") == 42 && copy != map);
  CHECK(map.erase(std::string_view("one")) == 1);
  map.erase(constant.find("two"));
  const auto cap = map.capacity();
  CHECK(map.erase(map.cbegin(), map.cend()) == map.end());
  CHECK(map.empty() && map.capacity() == cap);
  map.reserve(128);
  const auto reserved = map.capacity();
  for (int i = 0; i < 128; ++i) {
    map.try_emplace(std::to_string(i), i);
  }
  CHECK(map.capacity() == reserved);
  CHECK(maps::erase_if(map, [](const auto& entry) {
          return entry.second % 2 == 0;
        }) == 64);
  map.rehash(0);
  CHECK(map.size() == 64 && map.bucket_count() == map.capacity());
  const auto load = map.max_load_factor();
  CHECK(load == 1.0f);
  map.max_load_factor(0.1f);
  CHECK(map.max_load_factor() == load && map.load_factor() <= load);
  map.clear();
  map.rehash(0);
  CHECK(map.empty());

  // Direct construction: no mapped object construction on a duplicate key.
  maps::flat_hash_map<int, Constructed> objects;
  Constructed::constructions = 0;
  objects.try_emplace(1, 4, 5);
  CHECK(!objects.try_emplace(1, 100, 200).second &&
        Constructed::constructions == 1);
  objects.emplace(std::piecewise_construct, std::forward_as_tuple(2),
                  std::forward_as_tuple(7, 8));
  CHECK(objects.at(2).value == 15);
  maps::flat_hash_map<int, std::unique_ptr<int>> owned;
  owned.try_emplace(1, std::make_unique<int>(7));
  auto rejected = std::make_unique<int>(8);
  CHECK(!owned.try_emplace(1, std::move(rejected)).second && rejected &&
        *rejected == 8);

  maps::flat_hash_map<std::string, int, TextHash, TextEqual> custom(
      0, TextHash{17}, TextEqual{});
  custom.emplace("HELLO", 1);
  CHECK(custom.at(std::string_view("hello")) == 1 &&
        custom.hash_function().salt == 17);
  CHECK(!custom.try_emplace("Hello", 2).second);
  CHECK(custom.key_eq()("A", "a"));
  decltype(custom) other(0, TextHash{99}, TextEqual{});
  other.emplace("WORLD", 2);
  auto held = custom.find("hello");
  auto* address = &*held;
  custom.swap(other);
  CHECK(&*held == address && held == other.find("HELLO"));
  CHECK(custom.at("world") == 2 && custom.hash_function().salt == 99);
  decltype(custom) moved(std::move(other));
  CHECK(held == moved.find("hello"));
  moved.erase(held);

  enum class Id { one, two };
  maps::flat_hash_map<Id, int> enums;
  enums.emplace(Id::one, 1);
  CHECK(enums.at(Id::one) == 1);
  maps::flat_hash_map<bool, int> bools;
  bools[false] = 3;
  bools[true] = 4;
  CHECK(bools.size() == 2);
  maps::flat_hash_map<double, int> numbers;
  numbers[0.0] = 5;
  CHECK(numbers.at(-0.0) == 5);
  int pointed = 0;
  maps::flat_hash_map<int*, int> pointers;
  pointers[&pointed] = 9;
  CHECK(pointers.at(&pointed) == 9);
}

void NodesAndMerge() {
  using Map = maps::flat_hash_map<std::string, std::unique_ptr<int>>;
  Map a, b;
  a.emplace("first", std::make_unique<int>(1));
  a.emplace("duplicate", std::make_unique<int>(2));
  b.emplace("duplicate", std::make_unique<int>(3));
  auto node = a.extract(std::string_view("first"));
  CHECK(node && node.key() == "first" && *node.mapped() == 1 &&
        !a.contains("first"));
  node.key() = "changed";
  auto result = b.insert(std::move(node));
  CHECK(result.inserted && !result.node && !node &&
        *result.position->second == 1);
  node = a.extract(a.cbegin());
  auto failed = b.insert(std::move(node));
  CHECK(!failed.inserted && failed.node && !node && *failed.node.mapped() == 2);
  b.insert(b.cend(), std::move(failed.node));
  CHECK(
      failed.node);  // hint insertion leaves a rejected handle with its caller
  failed.node.key() = "second";
  b.insert(b.cend(), std::move(failed.node));
  CHECK(!failed.node && b.contains("second"));
  CHECK(!a.extract("absent"));
  typename Map::node_type empty;
  CHECK(!b.insert(std::move(empty)).inserted);
  a.emplace("third", std::make_unique<int>(4));
  a.emplace("duplicate", std::make_unique<int>(5));
  b.merge(a);
  CHECK(a.size() == 1 && *a.at("duplicate") == 5 && *b.at("duplicate") == 3);
#if !defined(BASE_MAP_TEST_ABSEIL)
  b.merge(b);
#endif
  CHECK(b.size() == 4);
  maps::flat_hash_map<std::string, std::unique_ptr<int>, TextHash, TextEqual>
      different(0, TextHash{13}, TextEqual{});
  different.emplace("FOURTH", std::make_unique<int>(6));
#if !defined(BASE_MAP_TEST_ABSEIL)
  b.merge(std::move(different));
#else
  // The local Abseil release fails to instantiate cross-hasher merge on MSVC
  // (private raw_hash_set member access). Exercise its node transfer instead.
  b.insert(different.extract("FOURTH"));
#endif
  CHECK(different.empty() && *b.at("FOURTH") == 6);
  auto cross_node = b.extract("FOURTH");
  CHECK(different.insert(std::move(cross_node)).inserted);
}

struct Allocations {
  std::unordered_map<void*, size_t> live;
  int copies = 0;
  size_t max_bytes = std::numeric_limits<size_t>::max();
};
template <class T, bool Propagate>
struct Alloc {
  using value_type = T;
  using propagate_on_container_copy_assignment = std::bool_constant<Propagate>;
  using propagate_on_container_move_assignment = std::bool_constant<Propagate>;
  using propagate_on_container_swap = std::bool_constant<Propagate>;
  using is_always_equal = std::false_type;
  template <class U>
  struct rebind {
    using other = Alloc<U, Propagate>;
  };
  std::shared_ptr<Allocations> state = std::make_shared<Allocations>();
  Alloc() = default;
  explicit Alloc(std::shared_ptr<Allocations> s) : state(std::move(s)) {}
  Alloc(const Alloc&) = default;  // copy the resource even for a move
  template <class U>
  Alloc(const Alloc<U, Propagate>& other) : state(other.state) {}
  size_t max_size() const { return state->max_bytes / sizeof(T); }
  T* allocate(size_t n) {
    if (n > max_size()) {
      throw std::bad_alloc();
    }
    auto p = std::allocator<T>{}.allocate(n);
    try {
      state->live.emplace(p, n * sizeof(T));
    } catch (...) {
      std::allocator<T>{}.deallocate(p, n);
      throw;
    }
    return p;
  }
  void deallocate(T* p, size_t n) {
    auto it = state->live.find(p);
    if (it == state->live.end() || it->second != n * sizeof(T)) {
      std::cerr << "allocator release mismatch: propagate=" << Propagate
                << " bytes=" << n * sizeof(T)
                << " recorded=" << (it == state->live.end() ? 0 : it->second)
                << '\n';
    }
    CHECK(it != state->live.end() && it->second == n * sizeof(T));
    state->live.erase(it);
    std::allocator<T>{}.deallocate(p, n);
  }
  Alloc select_on_container_copy_construction() const {
    ++state->copies;
    return *this;
  }
  template <class U>
  bool operator==(const Alloc<U, Propagate>& other) const {
    return state == other.state;
  }
};
template <bool P>
void AllocatorOwnership() {
  using Pair = std::pair<const int, std::string>;
  using A = Alloc<Pair, P>;
  using Map = maps::flat_hash_map<int, std::string, std::hash<int>,
                                  std::equal_to<int>, A>;
  auto x = std::make_shared<Allocations>(), y = std::make_shared<Allocations>();
  {
    Map a(A{x}), b(A{y});
    for (int i = 0; i < 80; ++i) {
      a.try_emplace(i, 50, 'a');
    }
    b.try_emplace(999, "old");
    Map copy(a);
    CHECK(copy == a && x->copies == 1);
    b = a;
    CHECK(b == a && b.get_allocator().state == (P ? x : y));
    Map moved(std::move(a), A{y});
    CHECK(moved.size() == 80 && a.empty());
    Map target(A{x});
    target.try_emplace(2, "replaced");
    target = std::move(moved);
    CHECK(target.size() == 80 && target.get_allocator().state == (P ? y : x));
    auto node = target.extract(3);
    Map destination(target.get_allocator());
    destination.insert(std::move(node));
    CHECK(destination.at(3).size() == 50);
    if constexpr (P) {
      target.swap(copy);
      CHECK(target.get_allocator().state == x &&
            copy.get_allocator().state == y);
    } else {
      auto it = target.begin();
      target.swap(copy);
      CHECK(it == copy.find(it->first));
    }
  }
  CHECK(x->live.empty() && y->live.empty());

  using SmallPair = std::pair<const int, int>;
  using SmallAlloc = Alloc<SmallPair, P>;
  using SmallMap = maps::flat_hash_map<int, int, std::hash<int>,
                                       std::equal_to<int>, SmallAlloc>;
  auto limited = std::make_shared<Allocations>();
  limited->max_bytes = sizeof(SmallPair) * 20;
  {
    SmallMap small(SmallAlloc{limited});
    small.reserve(small.max_size());
    for (size_t i = 0; i < small.max_size(); ++i) {
      small.emplace(static_cast<int>(i), 1);
    }
    CHECK(small.size() >= 14);
  }
  CHECK(limited->live.empty());

  std::array<std::byte, 65536> memory{};
  std::pmr::monotonic_buffer_resource resource(
      memory.data(), memory.size(), std::pmr::null_memory_resource());
  using PM =
      maps::flat_hash_map<int, std::string, std::hash<int>, std::equal_to<int>,
                          std::pmr::polymorphic_allocator<Pair>>;
  PM pm{typename PM::allocator_type{&resource}};
  pm.emplace(1, "pmr");
#if !defined(BASE_MAP_TEST_ABSEIL)
  // Abseil 20250512.2's node handle requires allocator assignment, which
  // polymorphic_allocator deletes. The base implementation reconstructs it.
  auto node = pm.extract(1);
  pm.insert(std::move(node));
#endif
  CHECK(pm.at(1) == "pmr");
#if !defined(BASE_MAP_TEST_ABSEIL)
  auto pm_node = pm.extract(1);
  typename PM::node_type empty;
  pm_node.swap(empty);
  CHECK(!pm_node && empty && empty.mapped() == "pmr");
  pm.insert(std::move(empty));
#endif
}

void DifferentialOperations() {
  maps::flat_hash_map<std::string, int> actual;
  std::unordered_map<std::string, int> expected;
  std::mt19937 rng(92321);
  for (int i = 0; i < 30000; ++i) {
    auto key = std::to_string(rng() % 256);
    switch (rng() % 8) {
      case 0:
        CHECK(actual.try_emplace(key, i).second ==
              expected.try_emplace(key, i).second);
        break;
      case 1:
        CHECK(actual.insert_or_assign(key, i).second ==
              expected.insert_or_assign(key, i).second);
        break;
      case 2:
        CHECK(actual.erase(key) == expected.erase(key));
        break;
      case 3:
        actual[key]++;
        expected[key]++;
        break;
      case 4:
        actual.rehash(rng() % 512);
        break;
      case 5: {
        auto copy = actual;
        actual = copy;
        break;
      }
      case 6: {
        auto node = actual.extract(key);
        if (node) {
          node.mapped()++;
          actual.insert(std::move(node));
          expected.at(key)++;
        }
        break;
      }
      default:
        CHECK(actual.contains(key) == expected.contains(key));
    }
    CHECK(actual.size() == expected.size());
    if (i % 127 == 0) {
      for (const auto& [k, v] : actual) {
        CHECK(expected.at(k) == v);
      }
    }
  }
}

int main() {
  CommonApi();
  NodesAndMerge();
#if !defined(BASE_MAP_TEST_ABSEIL)
  // Resource-ownership checks are a separate base regression suite. The local
  // Abseil build fails these checks for an unequal nonpropagating allocator.
  AllocatorOwnership<false>();
  AllocatorOwnership<true>();
#endif
  DifferentialOperations();
  std::cout << "flat hash map selected API tests passed\n";
}
