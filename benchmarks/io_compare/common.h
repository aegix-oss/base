#ifndef BASE_BENCHMARKS_IO_COMPARE_COMMON_H_
#define BASE_BENCHMARKS_IO_COMPARE_COMMON_H_

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifdef Yield
#undef Yield
#endif
#else
#include <arpa/inet.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace io_compare {

using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using namespace std::chrono_literals;

inline void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

// Keep target and traffic generator on separate allowed CPUs where supported.
// Cache the original mask before narrowing a thread's affinity.
inline int PinThread(size_t index) {
#if defined(_WIN32) || defined(__linux__)
  static const auto allowed = [] {
    std::vector<int> cpus;
#ifdef _WIN32
    DWORD_PTR process_mask = 0, system_mask = 0;
    Require(GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask),
            "cannot query CPU affinity");
    for (int cpu = 0; cpu < sizeof(DWORD_PTR) * 8; ++cpu)
      if (process_mask & (DWORD_PTR(1) << cpu)) cpus.push_back(cpu);
#else
    cpu_set_t mask;
    CPU_ZERO(&mask);
    Require(sched_getaffinity(0, sizeof(mask), &mask) == 0, "cannot query CPU affinity");
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
      if (CPU_ISSET(cpu, &mask)) cpus.push_back(cpu);
#endif
    Require(!cpus.empty(), "empty CPU affinity mask");
    return cpus;
  }();
  const int selected = allowed[std::min(index, allowed.size() - 1)];
#ifdef _WIN32
  Require(SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << selected) != 0,
          "cannot set CPU affinity");
#else
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(selected, &mask);
  Require(sched_setaffinity(0, sizeof(mask), &mask) == 0, "cannot set CPU affinity");
#endif
  return selected;
#else
  return -1;  // macOS does not expose a portable hard CPU affinity API.
#endif
}

// Process accounting includes every target thread, but never the peer process.
inline double CpuMs() {
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  Require(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user),
          "GetProcessTimes failed");
  auto ticks = [](FILETIME value) {
    return (uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
  };
  return double(ticks(kernel) + ticks(user)) / 10000.;
#else
  rusage usage{};
  Require(getrusage(RUSAGE_SELF, &usage) == 0, "getrusage failed");
  return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000. +
         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.;
#endif
}

// Windows CPU time is quantized; cycles are an additional diagnostic only.
inline uint64_t CpuCycles() {
#ifdef _WIN32
  ULONG64 cycles = 0;
  Require(QueryProcessCycleTime(GetCurrentProcess(), &cycles),
          "QueryProcessCycleTime failed");
  return cycles;
#else
  return 0;
#endif
}

inline in_addr UnicastAddress(const char* text) {
  in_addr address{};
  Require(inet_pton(AF_INET, text, &address) == 1, "expected an IPv4 address");
  const auto first = ntohl(address.s_addr) >> 24;
  Require(first && first != 127 && first < 224,
          "network benchmarks require non-loopback unicast IPv4 addresses");
  return address;
}

struct Options {
  std::string test;
  bool coroutine = false;
  int period_ms = 1;
  int samples = 10;
  int sample_ms = 2000;
  int warmup_ms = 2000;
  uint16_t port = 0;
  in_addr local{};
  in_addr remote{};
  bool peer_send = false;
  // Explicit base-only batch experiment. Zero keeps the normal full-size read.
  size_t udp_batch = 0;

  uint64_t Frames() const {
    return uint64_t(warmup_ms + samples * sample_ms + 1000) * 60 / 1000;
  }

  static Options Parse(int argc, char** argv) {
    Require(argc >= 3, "usage: program case callback|coroutine [period samples sample_ms warmup_ms port]");
    Options options;
    options.test = argv[1];
    Require(std::string(argv[2]) == "callback" || std::string(argv[2]) == "coroutine",
            "invalid completion mode");
    options.coroutine = std::string(argv[2]) == "coroutine";
    if (argc > 3) options.period_ms = std::stoi(argv[3]);
    if (argc > 4) options.samples = std::stoi(argv[4]);
    if (argc > 5) options.sample_ms = std::stoi(argv[5]);
    if (argc > 6) options.warmup_ms = std::stoi(argv[6]);
    if (options.test.starts_with("tcp_") || options.test.starts_with("udp_")) {
      Require(argc == 10, "network arguments: port local_ipv4 remote_ipv4");
      const auto port = std::stoi(argv[7]);
      Require(port >= 0 && port <= 65535, "invalid port");
      options.port = static_cast<uint16_t>(port);
      options.local = UnicastAddress(argv[8]);
      options.remote = UnicastAddress(argv[9]);
      Require(options.local.s_addr != options.remote.s_addr,
              "target and peer must run on different hosts");
    }
    Require(options.samples > 0 && options.sample_ms >= 100 && options.warmup_ms >= 0,
            "invalid measurement size");
    return options;
  }
};

struct Sample {
  double wall_ms = 0;
  double cpu_ms = 0;
  uint64_t cycles = 0;
  uint64_t operations = 0;
  uint64_t bytes = 0;
  uint64_t frames = 0;
};

// One recorder per target. No output, sorting, or growth during measurement.
class Recorder {
 public:
  explicit Recorder(const Options& options, bool collect_lateness = true)
      : options_(options) {
    samples_.reserve(options.samples);
    if (collect_lateness) {
      errors_.reserve(size_t(options.samples) * options.sample_ms * 2 + 1024);
    }
  }

  void Start() {
    origin_ = Clock::now();
    boundary_ = origin_ + std::chrono::milliseconds(options_.warmup_ms);
  }

  bool Done() const { return samples_.size() == size_t(options_.samples); }

  bool Tick(uint64_t operations, uint64_t bytes = 0, uint64_t frames = 0,
            const Time* expected = nullptr) {
    if (Done()) return false;
    const auto now = Clock::now();
    if (measuring_) {
      operations_ += operations;
      bytes_ += bytes;
      frames_ += frames;
      if (expected) {
        Require(errors_.size() < errors_.capacity(), "timing sample capacity exhausted");
        errors_.push_back(std::chrono::duration<double, std::micro>(now - *expected).count());
      }
    }
    if (now < boundary_) return true;
    const double cpu = CpuMs();
    const auto cycles = CpuCycles();
    if (measuring_) {
      samples_.push_back({std::chrono::duration<double, std::milli>(now - last_).count(),
                          cpu - last_cpu_, cycles - last_cycles_,
                          operations_, bytes_, frames_});
    }
    measuring_ = true;
    last_ = now;
    last_cpu_ = cpu;
    last_cycles_ = cycles;
    operations_ = bytes_ = frames_ = 0;
    boundary_ += std::chrono::milliseconds(options_.sample_ms);
    return !Done();
  }

  void Print(const char* library, int version = 0) const {
    Require(Done(), "measurement did not reach every sample window");
    std::cout << std::fixed << std::setprecision(6)
              << "{\"library\":\"" << library << "\",\"version\":" << version
              << ",\"case\":\"" << options_.test << "\",\"mode\":\""
              << (options_.coroutine ? "coroutine" : "callback")
              << "\",\"period_ms\":" << options_.period_ms << ",\"samples\":[";
    bool comma = false;
    for (const auto& s : samples_) {
      if (comma) std::cout << ',';
      comma = true;
      std::cout << "{\"wall_ms\":" << s.wall_ms << ",\"cpu_ms\":" << s.cpu_ms
                << ",\"cpu_percent\":" << s.cpu_ms / s.wall_ms * 100.
                << ",\"cycles\":" << s.cycles << ",\"operations\":" << s.operations
                << ",\"bytes\":" << s.bytes << ",\"frames\":" << s.frames << '}';
    }
    std::cout << "],\"lateness_us\":[";
    comma = false;
    for (double error : errors_) {
      if (comma) std::cout << ',';
      comma = true;
      std::cout << error;
    }
    std::cout << "]}\n";
  }

 private:
  Options options_;
  Time origin_, boundary_, last_;
  bool measuring_ = false;
  double last_cpu_ = 0;
  uint64_t last_cycles_ = 0;
  uint64_t operations_ = 0, bytes_ = 0, frames_ = 0;
  std::vector<Sample> samples_;
  std::vector<double> errors_;
};

inline uint64_t FrameEnd(uint64_t frame) { return frame * 1250000 / 60; }

inline size_t FrameSize(uint64_t frame) {
  return static_cast<size_t>(FrameEnd(frame + 1) - FrameEnd(frame));
}

inline Time FrameTime(Time start, uint64_t frame) {
  return start + std::chrono::nanoseconds(frame * 1000000000ull / 60);
}

inline std::byte Pattern(uint64_t offset) {
  return std::byte((offset * 131 + 7) & 255);
}

// Compile byte loops once for every adapter. Inlining them into different
// coroutine state machines can otherwise dominate the measured library cost.
void Fill(std::byte* bytes, size_t size, uint64_t offset);

void VerifyPayload(const std::byte* bytes, size_t size, uint64_t offset);

inline void Store64(std::byte* data, uint64_t value) {
  for (int i = 0; i < 8; ++i) data[i] = std::byte(value >> (8 * i));
}

inline uint64_t Load64(const std::byte* data) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) value |= uint64_t(std::to_integer<unsigned char>(data[i])) << (8 * i);
  return value;
}

class Verifier {
 public:
  void Consume(const std::byte* data, size_t size, bool udp) {
    size_t begin = 0;
    if (udp) {
      Require(size >= 16 && Load64(data) == packets_ && Load64(data + 8) == bytes_,
              "UDP loss, reordering, duplicate, or invalid header");
      begin = 16;
    }
    VerifyPayload(data + begin, size - begin, bytes_ + begin);
    bytes_ += size;
    ++packets_;
    while (FrameEnd(frames_ + 1) <= bytes_) ++frames_;
  }

  uint64_t bytes() const { return bytes_; }
  uint64_t frames() const { return frames_; }

 private:
  uint64_t bytes_ = 0, packets_ = 0, frames_ = 0;
};

}  // namespace io_compare

#endif  // BASE_BENCHMARKS_IO_COMPARE_COMMON_H_
