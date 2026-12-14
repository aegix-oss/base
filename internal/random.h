#ifndef BASE_INTERNAL_RANDOM_H_
#define BASE_INTERNAL_RANDOM_H_
#include <cstddef>
#include <span>
#include "base/statusor.h"
namespace base::internal {
using RandomRead = StatusOr<size_t> (*)(std::span<std::byte>, void*);
// Internal completion loop, also used to inject short reads/failures in tests.
Status FillSecureRandomWith(std::span<std::byte> output,
                            RandomRead read,
                            void* context);
}  // namespace base::internal
#endif
