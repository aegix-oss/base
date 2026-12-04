#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

constexpr unsigned int kGrndNonblock = 0x0001u;
constexpr unsigned int kGrndRandom = 0x0002u;

}  // namespace

extern "C" ssize_t getrandom(void* buf, size_t buflen, unsigned int flags) {
  if ((flags & ~(kGrndNonblock | kGrndRandom)) != 0u) {
    errno = EINVAL;
    return -1;
  }

#if defined(SYS_getrandom)
  long rc = syscall(SYS_getrandom, buf, buflen, flags);
  if (rc >= 0) {
    return static_cast<ssize_t>(rc);
  }
  if (errno != ENOSYS) {
    return -1;
  }
#elif defined(__NR_getrandom)
  long rc = syscall(__NR_getrandom, buf, buflen, flags);
  if (rc >= 0) {
    return static_cast<ssize_t>(rc);
  }
  if (errno != ENOSYS) {
    return -1;
  }
#endif

  const char* device = (flags & kGrndRandom) ? "/dev/random" : "/dev/urandom";
  int open_flags = O_RDONLY;
  if ((flags & kGrndNonblock) != 0u) {
    open_flags |= O_NONBLOCK;
  }

  int fd = open(device, open_flags);
  if (fd < 0) {
    return -1;
  }

  size_t total = 0;
  char* out = static_cast<char*>(buf);
  while (total < buflen) {
    ssize_t n = read(fd, out + total, buflen - total);
    if (n > 0) {
      total += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) {
      errno = EIO;
      close(fd);
      return -1;
    }
    if (errno == EINTR) {
      continue;
    }
    close(fd);
    return -1;
  }

  if (close(fd) != 0) {
    return -1;
  }

  return static_cast<ssize_t>(total);
}
