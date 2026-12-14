#include "common.h"

namespace io_compare {

void Fill(std::byte* bytes, size_t size, uint64_t offset) {
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = Pattern(offset + i);
  }
}

void VerifyPayload(const std::byte* bytes, size_t size, uint64_t offset) {
  for (size_t i = 0; i < size; ++i) {
    Require(bytes[i] == Pattern(offset + i), "payload mismatch");
  }
}

}  // namespace io_compare
