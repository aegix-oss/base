// Simulate kernels without mmsg support without changing production code.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <sys/socket.h>

#include <cerrno>

extern "C" int __wrap_sendmmsg(int, mmsghdr*, unsigned count, int) {
#if defined(BASE_UDP_TEST_MMSG_LATE_FAILURE)
  if (count == 0) {
    return 0;
  }
#endif
  errno = ENOSYS;
  return -1;
}

extern "C" int __wrap_recvmmsg(int, mmsghdr*, unsigned count, int, timespec*) {
#if defined(BASE_UDP_TEST_MMSG_LATE_FAILURE)
  if (count == 0) {
    return 0;
  }
#endif
  errno = ENOSYS;
  return -1;
}

// 32-bit musl redirects recvmmsg to its time64 entry point.
extern "C" int __wrap___recvmmsg_time64(int fd,
                                        mmsghdr* messages,
                                        unsigned count,
                                        int flags,
                                        timespec* timeout) {
  return __wrap_recvmmsg(fd, messages, count, flags, timeout);
}
