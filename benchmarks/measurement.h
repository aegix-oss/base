#pragma once
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#if defined(_WIN32)
#include <malloc.h>
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace measurement {
inline thread_local bool counting = false;
inline thread_local uint64_t allocations = 0, bytes = 0;
inline void Count(size_t n) {
  if (counting) {
    ++allocations;
    bytes += n;
  }
}
inline double CpuMs() {
#if defined(_WIN32)
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
    std::abort();
  auto ticks = [](FILETIME t) {
    return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
  };
  return (ticks(kernel) + ticks(user)) / 10000.0;
#else
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage)) std::abort();
  return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0 +
         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
#endif
}
inline uint64_t Cycles() {
#if defined(_WIN32)
  ULONG64 result = 0;
  if (!QueryProcessCycleTime(GetCurrentProcess(), &result)) std::abort();
  return result;
#else
  return 0;
#endif
}
template <class F>
void Run(const char* name, size_t size, size_t operations, F&& function) {
  // One timed pass and one allocation-counting pass. Accounting instrumentation
  // is disabled in the timed pass; both implementations use the same hooks.
  const double cpu = CpuMs();
  const auto cycles = Cycles();
  const auto start = std::chrono::steady_clock::now();
  const auto sum = function();
  const auto elapsed = std::chrono::duration<double, std::nano>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  const auto used_cycles = Cycles() - cycles;
  const auto used_cpu = CpuMs() - cpu;
  allocations = bytes = 0;
  counting = true;
  const auto allocation_sum = function();
  counting = false;
  std::cout << name << ',' << size << ',' << operations << ','
            << elapsed / operations << ',' << used_cpu << ',' << used_cycles
            << ',' << allocations << ',' << bytes << ',' << sum + allocation_sum
            << '\n';
}
inline void Header() {
  std::cout << "scenario,size,operations,ns_per_op,cpu_ms,cpu_cycles,"
               "allocations,allocated_bytes,checksum\n";
}
}  // namespace measurement

// Executable-local hooks; aligned and ordinary allocations are both counted.
void* operator new(std::size_t n) {
  if (void* p = std::malloc(n ? n : 1)) {
    measurement::Count(n);
    return p;
  }
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }
void* operator new(std::size_t n, std::align_val_t align) {
  const size_t a = static_cast<size_t>(align);
  void* p = nullptr;
#if defined(_WIN32)
  p = _aligned_malloc(n ? n : 1, a);
#else
  if (posix_memalign(&p, a, n ? n : 1)) p = nullptr;
#endif
  if (!p) throw std::bad_alloc();
  measurement::Count(n);
  return p;
}
void operator delete(void* p, std::align_val_t) noexcept {
#if defined(_WIN32)
  _aligned_free(p);
#else
  std::free(p);
#endif
}
void operator delete(void* p, std::size_t, std::align_val_t a) noexcept {
  ::operator delete(p, a);
}
void* operator new[](std::size_t n, std::align_val_t a) {
  return ::operator new(n, a);
}
void operator delete[](void* p, std::align_val_t a) noexcept {
  ::operator delete(p, a);
}
void operator delete[](void* p, std::size_t, std::align_val_t a) noexcept {
  ::operator delete(p, a);
}
