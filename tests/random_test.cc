#include "base/random.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <vector>
#include "base/internal/random.h"
#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

int main() {
  CHECK(base::FillSecureRandom({}).ok());
  std::vector<std::byte> bytes(1024 * 1024);
  CHECK(base::FillSecureRandom(bytes).ok());
  CHECK(std::any_of(bytes.begin(), bytes.end(),
                    [](auto b) { return b != std::byte{}; }));
  int calls = 0;
  auto short_read = [](std::span<std::byte> out,
                       void* ctx) -> base::StatusOr<size_t> {
    ++*static_cast<int*>(ctx);
    const auto n = std::min<size_t>(7, out.size());
    std::fill_n(out.begin(), n, std::byte{42});
    return n;
  };
  std::array<std::byte, 20> out{};
  CHECK(base::internal::FillSecureRandomWith(out, short_read, &calls).ok());
  CHECK(calls == 3 && std::all_of(out.begin(), out.end(),
                                  [](auto b) { return b == std::byte{42}; }));
  calls = 0;
  auto fail = [](std::span<std::byte> out,
                 void* ctx) -> base::StatusOr<size_t> {
    if (++*static_cast<int*>(ctx) == 2) {
      return base::UnavailableError("injected OS failure");
    }
    out[0] = std::byte{1};
    return size_t{1};
  };
  CHECK(base::IsUnavailable(
      base::internal::FillSecureRandomWith(out, fail, &calls)));
  CHECK(calls ==
        2);  // No weak-random fallback or continued reads after failure.
  auto zero = [](std::span<std::byte>, void*) -> base::StatusOr<size_t> {
    return size_t{0};
  };
  CHECK(base::IsInternal(
      base::internal::FillSecureRandomWith(out, zero, nullptr)));
  auto oversize = [](std::span<std::byte> out,
                     void*) -> base::StatusOr<size_t> {
    return out.size() + 1;
  };
  CHECK(base::IsInternal(
      base::internal::FillSecureRandomWith(out, oversize, nullptr)));
}
