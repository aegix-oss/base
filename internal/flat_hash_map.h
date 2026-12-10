// Copyright 2017 The Abseil Authors
// Copyright 2025 The Abseil Authors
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
// Modified for base from Abseil 20250512.2: control-byte group matching,
// triangular probing and WeakMix adapted; independent container/storage code.
// See third_party/abseil/NOTICE.
#ifndef BASE_INTERNAL_FLAT_HASH_MAP_H_
#define BASE_INTERNAL_FLAT_HASH_MAP_H_

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#if defined(_MSC_VER)
#include <intrin.h>
#define BASE_DETAIL_HASH_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define BASE_DETAIL_HASH_INLINE inline __attribute__((always_inline))
#else
#define BASE_DETAIL_HASH_INLINE inline
#endif

#if !defined(BASE_FLAT_HASH_MAP_PORTABLE) && \
    (defined(__SSE2__) || defined(_M_X64) || \
     (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#include <emmintrin.h>
#define BASE_DETAIL_HASH_SSE2 1
#elif !defined(BASE_FLAT_HASH_MAP_PORTABLE) && defined(__aarch64__) && \
    defined(__ARM_NEON) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#define BASE_DETAIL_HASH_NEON 1
#endif

namespace base::flat_hash_internal {
inline constexpr int8_t kEmpty = -128;
inline constexpr int8_t kDeleted = -2;

// The group primitives are adapted from hashtable_control_bytes.h. The
// portable representation uses the MSB of each byte as a bit of the mask.
class Group {
 public:
#if defined(BASE_DETAIL_HASH_SSE2)
  static constexpr size_t kWidth = 16;
  static constexpr int kShift = 0;
  explicit Group(const int8_t* p)
      : ctrl_(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p))) {}
  uint64_t Match(int8_t h) const {
    return static_cast<unsigned>(
        _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_set1_epi8(h), ctrl_)));
  }
  uint64_t Empty() const { return Match(kEmpty); }
  uint64_t NonFull() const {
    return static_cast<unsigned>(_mm_movemask_epi8(ctrl_));
  }

 private:
  __m128i ctrl_;
#else
  static constexpr size_t kWidth = 8;
  static constexpr int kShift = 3;
  explicit Group(const int8_t* p) {
    std::memcpy(&ctrl_, p, sizeof(ctrl_));
    if constexpr (std::endian::native == std::endian::big) {
      ctrl_ = 0;
      for (unsigned i = 0; i < 8; ++i) {
        ctrl_ |= uint64_t(static_cast<uint8_t>(p[i])) << (i * 8);
      }
    }
  }
  uint64_t Match(int8_t h) const {
#if defined(BASE_DETAIL_HASH_NEON)
    const auto bytes = vreinterpret_u8_u64(vcreate_u64(ctrl_));
    return vget_lane_u64(vreinterpret_u64_u8(vceq_u8(
                             bytes, vdup_n_u8(static_cast<uint8_t>(h)))),
                         0) &
           kMsbs;
#else
    // Possible adjacent-byte false positives only concern full slots; the
    // actual integer-key comparison below rejects them.
    constexpr uint64_t lsbs = 0x0101010101010101ULL;
    const auto x = ctrl_ ^ (lsbs * static_cast<uint8_t>(h));
    return (x - lsbs) & ~x & kMsbs;
#endif
  }
  uint64_t Empty() const { return (ctrl_ & ~(ctrl_ << 6)) & kMsbs; }
  uint64_t NonFull() const { return ctrl_ & kMsbs; }

 private:
  static constexpr uint64_t kMsbs = 0x8080808080808080ULL;
  uint64_t ctrl_;
#endif
 public:
  static size_t First(uint64_t mask) {
    assert(mask);
    return std::countr_zero(mask) >> kShift;
  }
  static size_t Last(uint64_t mask) {
    assert(mask);
    return (63 - std::countl_zero(mask)) >> kShift;
  }
};

// From raw_hash_set.h::probe_seq. Power-of-two group counts are visited once
// by the triangular progression; mirrored control bytes allow wrapped loads.
class Probe {
 public:
  Probe(size_t hash, size_t mask) : mask_(mask), offset_(hash & mask) {}
  size_t offset(size_t i = 0) const { return (offset_ + i) & mask_; }
  void next() {
    step_ += Group::kWidth;
    offset_ = (offset_ + step_) & mask_;
  }

 private:
  size_t mask_, offset_, step_ = 0;
};

// Adapted from hash/internal/hash.h::MixingHashState::WeakMix: one multiply
// and byte swap for integer keys, with a fixed seed for this OS-handle
// registry. This is not a keyed hash for attacker-controlled arbitrary keys.
inline uint64_t Mix(uint64_t x) noexcept {
  const uint64_t n = (x ^ 0x243f6a8885a308d3ULL) * 0xdcb22ca68cb134edULL;
  if constexpr (sizeof(size_t) < 8) {
    return n ^ (n >> 32);
  }
#if defined(_MSC_VER)
  return _byteswap_uint64(n);
#elif defined(__GNUC__) || defined(__clang__)
  return __builtin_bswap64(n);
#else
  uint64_t reversed = 0;
  for (unsigned i = 0; i < 8; ++i) {
    reversed |= ((n >> (8 * i)) & 255) << (56 - 8 * i);
  }
  return reversed;
#endif
}
}  // namespace base::flat_hash_internal

#endif
