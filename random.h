#ifndef BASE_RANDOM_H_
#define BASE_RANDOM_H_

#include <cstddef>
#include <span>

#include "base/status.h"

namespace base {
// Fills every byte using the OS cryptographic random source. Thread-safe,
// independent of Executor/coroutines. Empty output succeeds. No PRNG fallback.
// On failure callers must discard the output (which may be partially filled).
Status FillSecureRandom(std::span<std::byte> output);
}  // namespace base
#endif  // BASE_RANDOM_H_
