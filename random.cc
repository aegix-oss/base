#include "base/random.h"

#include <algorithm>
#include <cerrno>
#include <string>

#include "base/internal/random.h"

#if defined(_WIN32)
// bcrypt.h requires the Windows types to be declared first.
// clang-format off
#include <windows.h>
#include <bcrypt.h>
// clang-format on
#elif defined(__linux__) || defined(__ANDROID__)
#include <sys/random.h>
#elif defined(__APPLE__)
#include <sys/random.h>
#include <unistd.h>
#endif

namespace base {
namespace {
StatusOr<size_t> ReadSystemRandom(std::span<std::byte> out, void*) {
#if defined(_WIN32)
  const auto status = BCryptGenRandom(
      nullptr, reinterpret_cast<PUCHAR>(out.data()),
      static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (status < 0) {
    return InternalError("BCryptGenRandom failed: " + std::to_string(status));
  }
  return out.size();
#elif defined(__linux__) || defined(__ANDROID__)
  ssize_t count;
  do {
    count = getrandom(out.data(), out.size(), 0);
  } while (count < 0 && errno == EINTR);
  if (count < 0) {
    return ErrnoToStatus(errno, "getrandom");
  }
  return static_cast<size_t>(count);
#elif defined(__APPLE__)
  // getentropy accepts at most 256 bytes per invocation.
  const size_t count = std::min<size_t>(out.size(), 256);
  int result;
  do {
    result = getentropy(out.data(), count);
  } while (result < 0 && errno == EINTR);
  if (result < 0) {
    return ErrnoToStatus(errno, "getentropy");
  }
  return count;
#else
  return UnimplementedError("No OS secure random source on this platform");
#endif
}
}  // namespace

Status internal::FillSecureRandomWith(std::span<std::byte> output,
                                      RandomRead read,
                                      void* context) {
  if (!read) {
    return InvalidArgumentError("Missing random reader");
  }
  while (!output.empty()) {
    const auto chunk =
        output.first(std::min<size_t>(output.size(), 256 * 1024));
    auto count = read(chunk, context);
    if (!count.ok()) {
      return count.status();
    }
    if (*count == 0 || *count > chunk.size()) {
      return InternalError("Invalid secure random read length");
    }
    output = output.subspan(*count);
  }
  return OkStatus();
}

Status FillSecureRandom(std::span<std::byte> output) {
  return internal::FillSecureRandomWith(output, ReadSystemRandom, nullptr);
}
}  // namespace base
