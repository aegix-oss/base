#pragma once

#include <cstddef>
#include <type_traits>

// Borrowed scatter/gather views; storage remains owned by the receive buffer.
// Windows uses the same field types and layout as the existing native polyfill.
// POSIX platforms use the system definition.
#if defined(_WIN32)
struct iovec {
  void* iov_base;
  size_t iov_len;
};
static_assert(std::is_standard_layout_v<iovec>);
static_assert(offsetof(iovec, iov_base) == 0);
static_assert(offsetof(iovec, iov_len) == sizeof(void*));
#else
#include <sys/uio.h>
#endif
