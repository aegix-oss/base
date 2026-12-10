#include "base/flat_hash_map.h"

#include <cstdlib>
#include <iostream>
#include <random>
#include <unordered_map>
#include <vector>

#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

static int allocation_budget = -1;
static int outstanding_allocations = 0;
void* operator new(std::size_t n) {
  if (allocation_budget == 0) {
    throw std::bad_alloc();
  }
  if (allocation_budget > 0) {
    --allocation_budget;
  }
  void* p = std::malloc(n ? n : 1);
  if (!p) {
    throw std::bad_alloc();
  }
  ++outstanding_allocations;
  return p;
}
void operator delete(void* p) noexcept {
  if (p) {
    --outstanding_allocations;
    std::free(p);
  }
}
void operator delete(void* p, std::size_t) noexcept {
  ::operator delete(p);
}
void* operator new[](std::size_t n) {
  return ::operator new(n);
}
void operator delete[](void* p) noexcept {
  ::operator delete(p);
}
void operator delete[](void* p, std::size_t) noexcept {
  ::operator delete(p);
}

struct alignas(128) Value {
  static inline int live = 0;
  static inline bool fail = false;
  int value;
  explicit Value(int n) : value(n) {
    if (fail) {
      throw std::runtime_error("injected");
    }
    ++live;
  }
  Value(Value&& other) noexcept : value(other.value) { ++live; }
  Value(const Value&) = delete;
  ~Value() { --live; }
};

struct ThrowingValue {
  static inline int live = 0, copies_left = -1;
  int value;
  explicit ThrowingValue(int n) : value(n) { ++live; }
  ThrowingValue(const ThrowingValue& other) : value(other.value) {
    if (copies_left == 0) {
      throw std::runtime_error("copy");
    }
    if (copies_left > 0) {
      --copies_left;
    }
    ++live;
  }
  ThrowingValue(ThrowingValue&& other) noexcept(false) : value(other.value) {
    ++live;
  }
  ~ThrowingValue() { --live; }
};
struct ThrowingHash {
  static inline int calls_left = -1;
  size_t operator()(int n) const {
    if (calls_left == 0) {
      throw std::runtime_error("hash");
    }
    if (calls_left > 0) {
      --calls_left;
    }
    return std::hash<int>{}(n);
  }
};

void ExceptionSafety() {
  using Map = base::flat_hash_map<int, ThrowingValue, ThrowingHash>;
  {
    Map map;
    for (int i = 0; i < 40; ++i) {
      map.try_emplace(i, i);
    }
    const int allocations = outstanding_allocations;
    for (int fail_at : {0, 5, 39}) {
      ThrowingValue::copies_left = fail_at;
      try {
        map.reserve(1024);
        CHECK(false);
      } catch (const std::runtime_error&) {
      }
      ThrowingValue::copies_left = -1;
      CHECK(ThrowingValue::live == 40 &&
            outstanding_allocations == allocations);
      for (int i = 0; i < 40; ++i) {
        CHECK(map.at(i).value == i);
      }
    }
    ThrowingHash::calls_left = 3;
    try {
      map.rehash(1024);
      CHECK(false);
    } catch (const std::runtime_error&) {
    }
    ThrowingHash::calls_left = -1;
    CHECK(ThrowingValue::live == 40 && map.size() == 40 &&
          outstanding_allocations == allocations);
    ThrowingValue::copies_left = 5;
    try {
      Map copy(map);
      CHECK(false);
    } catch (const std::runtime_error&) {
    }
    ThrowingValue::copies_left = -1;
    CHECK(ThrowingValue::live == 40 && outstanding_allocations == allocations);
    while (map.size() < map.capacity() * 7 / 8) {
      const int n = static_cast<int>(map.size());
      map.try_emplace(n, n);
    }
    const auto before = map.size();
    ThrowingValue input(999);
    ThrowingValue::copies_left = 0;
    try {
      map.try_emplace(999, input);
      CHECK(false);
    } catch (const std::runtime_error&) {
    }
    ThrowingValue::copies_left = -1;
    CHECK(map.size() == before && !map.contains(999));
  }
  CHECK(ThrowingValue::live == 0);
}

int main() {
  ExceptionSafety();
  {
    base::flat_hash_map<int, std::unique_ptr<int>> map;
    map.emplace(3, std::make_unique<int>(7));
    const int outstanding = outstanding_allocations;
    for (int budget : {0}) {
      allocation_budget = budget;
      try {
        map.reserve(1024);
        CHECK(false);
      } catch (const std::bad_alloc&) {
      }
      allocation_budget = -1;
      CHECK(outstanding_allocations == outstanding && map.size() == 1 &&
            *map.find(3)->second == 7);
    }
  }
  {
    base::flat_hash_map<uint64_t, std::unique_ptr<int>> map;
    CHECK(map.empty() && map.begin() == map.end() && !map.contains(0));
    map.reserve(100);
    const auto capacity = map.capacity();
    for (uint64_t i = 0; i < 100; ++i) {
      CHECK(map.emplace(i * 64, std::make_unique<int>(static_cast<int>(i)))
                .second);
    }
    CHECK(map.capacity() == capacity);
    auto duplicate = std::make_unique<int>(999);
    CHECK(!map.emplace(64, std::move(duplicate)).second && duplicate &&
          *duplicate == 999);
    auto moved = std::move(map);
    CHECK(map.empty() && moved.size() == 100);
    for (const auto& [key, value] : moved) {
      CHECK(*value == key / 64);
    }
    const auto& const_map = moved;
    CHECK(const_map.find(64)->second && const_map.contains(64));
    CHECK(const_map.find(UINT64_MAX) == const_map.end());
    for (auto it = moved.begin(); it != moved.end();) {
      auto old = it++;
      moved.erase(old);
    }
    CHECK(moved.empty());
    moved.emplace(UINT64_MAX, std::make_unique<int>(7));
    map = std::move(moved);
    CHECK(*map.find(UINT64_MAX)->second == 7 && moved.empty());
    CHECK(map.erase(UINT64_MAX) == 1 && map.erase(UINT64_MAX) == 0);
  }
  {
    // Adversarial collisions force multiple probe groups and wrap-around.
    base::flat_hash_map<uint64_t, int> map;
    map.reserve(128);
    std::vector<uint64_t> keys;
    for (uint64_t k = 0; keys.size() < 120; ++k) {
      if (((base::flat_hash_internal::Mix(k) >> 7) & 255) == 250) {
        keys.push_back(k);
      }
    }
    for (auto k : keys) {
      CHECK(map.emplace(k, 42).second);
    }
    for (size_t i = 0; i < keys.size(); i += 2) {
      CHECK(map.erase(keys[i]) == 1);
    }
    for (size_t i = 1; i < keys.size(); i += 2) {
      CHECK(map.find(keys[i])->second == 42);
    }
    for (size_t i = 0; i < keys.size(); i += 2) {
      CHECK(map.emplace(keys[i], 43).second);
    }
    CHECK(map.size() == keys.size());
  }
  {
    // Compare long mixed insertion/lookup/deletion histories with an
    // independent reference, including tiny tables and rehashes triggered by
    // tombstones.
    std::mt19937_64 rng(721948);
    base::flat_hash_map<int64_t, int> map;
    std::unordered_map<int64_t, int> reference;
    for (int step = 0; step < 250000; ++step) {
      const int64_t key = static_cast<int64_t>(rng() % 4096) - 2048;
      switch (rng() % 4) {
        case 0: {
          auto a = map.emplace(key, step);
          auto b = reference.emplace(key, step);
          CHECK(a.second == b.second && a.first->second == b.first->second);
          break;
        }
        case 1:
          CHECK(map.erase(key) == reference.erase(key));
          break;
        default: {
          auto a = map.find(key);
          auto b = reference.find(key);
          CHECK((a == map.end()) == (b == reference.end()));
          if (a != map.end()) {
            CHECK(a->second == b->second);
          }
        }
      }
      CHECK(map.size() == reference.size());
      if (step % 4096 == 0) {
        for (const auto& [k, v] : map) {
          CHECK(reference.at(k) == v);
        }
      }
    }
    CHECK(map.capacity() <= 8192);  // churn must not cause unbounded growth
  }
  {
    base::flat_hash_map<int, Value> map;
    for (int i = 0; i < 200; ++i) {
      map.emplace(i, i);
    }
    CHECK(Value::live == 200);
    for (auto& [k, v] : map) {
      CHECK(reinterpret_cast<uintptr_t>(&v) % alignof(Value) == 0 &&
            k == v.value);
    }
    Value::fail = true;
    try {
      map.emplace(1000, 1);
      CHECK(false);
    } catch (const std::runtime_error&) {
    }
    CHECK(map.size() == 200 && !map.contains(1000) && Value::live == 200);
    Value::fail = false;
    try {
      map.reserve(SIZE_MAX);
      CHECK(false);
    } catch (const std::length_error&) {
    }
    CHECK(map.size() == 200);
    map.reserve(4096);
    CHECK(Value::live == 200);
  }
  CHECK(Value::live == 0);
  {
    // Insertion arguments referencing mapped values survive table growth.
    base::flat_hash_map<int, std::unique_ptr<int>> map;
    const int limit =
        static_cast<int>(base::flat_hash_internal::Group::kWidth * 7 / 8);
    for (int i = 0; i < limit; ++i) {
      map.emplace(i, std::make_unique<int>(i));
    }
    map.emplace(999, std::move(map.find(0)->second));
    CHECK(*map.find(999)->second == 0 && !map.find(0)->second);
  }
  std::cout
      << "flat hash map differential, ownership and collision tests passed\n";
}
