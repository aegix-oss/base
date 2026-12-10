#include "measurement.h"
#ifndef BASE_BENCHMARK_MAP_HEADER
#define BASE_BENCHMARK_MAP_HEADER "base/flat_hash_map.h"
#define BASE_BENCHMARK_MAP base::flat_hash_map
#endif
#include BASE_BENCHMARK_MAP_HEADER
#include <algorithm>
#include <memory>
#include <numeric>
#include <random>
#include <vector>

int main() {
  measurement::Header();
  for (size_t count : {16, 256, 4096, 65536}) {
    using Map = BASE_BENCHMARK_MAP<uint64_t, std::unique_ptr<uint64_t>>;
    std::vector<uint64_t> keys(count);
    for (size_t i = 0; i < count; ++i) keys[i] = i * 64 + 4;
    std::mt19937 rng(3157);
    std::shuffle(keys.begin(), keys.end(), rng);
    Map map;
    map.reserve(count);
    for (auto key : keys) map.emplace(key, std::make_unique<uint64_t>(key));
    constexpr size_t lookups = 4000000;
    measurement::Run("lookup_hit", count, lookups, [&] {
      uint64_t sum = 0;
      for (size_t i = 0; i < lookups; ++i)
        sum += *map.find(keys[i & (count - 1)])->second;
      return sum;
    });
    measurement::Run("lookup_miss", count, lookups, [&] {
      uint64_t sum = 0;
      for (size_t i = 0; i < lookups; ++i)
        sum += map.contains(keys[i & (count - 1)] | (uint64_t{1} << 63));
      return sum;
    });
    constexpr size_t changes = 250000;
    measurement::Run("erase_insert", count, changes, [&] {
      uint64_t sum = 0;
      for (size_t i = 0; i < changes; ++i) {
        const auto key = keys[i & (count - 1)];
        sum += map.erase(key);
        sum += map.emplace(key, std::make_unique<uint64_t>(key)).second;
      }
      return sum;
    });
    measurement::Run("build", count, count, [&] {
      Map fresh;
      fresh.reserve(count);
      for (auto key : keys) fresh.emplace(key, std::make_unique<uint64_t>(key));
      return fresh.size();
    });
  }
}
