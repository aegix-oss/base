#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include "base/check.h"
#include "base/statusor.h"
#if defined(_WIN32)
#include <crtdbg.h>
#include <windows.h>
#endif

#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

class Sink : public base::Logger {
 public:
  bool enabled = true;
  bool echo = false;
  std::string expected;
  std::mutex mutex;
  std::vector<std::string> messages;
  bool IsEnabled(base::LogLevel) const noexcept override { return enabled; }
  void Log(base::LogLevel,
           std::string_view,
           std::string_view message) noexcept override {
    Save(message);
  }
  void Log(base::LogLevel,
           std::string_view file,
           int line,
           std::string_view function,
           std::string_view message) noexcept override {
    CHECK(!file.empty() && line > 0 && !function.empty());
    Save(message);
  }
  void Save(std::string_view message) noexcept {
    std::lock_guard lock(mutex);
    CHECK(expected.empty() || message.find(expected) != std::string_view::npos);
    if (echo) {
      std::fwrite(message.data(), 1, message.size(), stderr);
      std::fputc('\n', stderr);
    }
    messages.emplace_back(message);
  }
};
int ThrowArgument() {
  throw 1;
}
void Limited(std::atomic<int>& arguments) {
  BASE_LOG_EVERY_N_SEC(Warning, 1, "limited {}", ++arguments);
}
void Once(std::atomic<int>& arguments) {
  BASE_LOG_ONCE(Info, "once {}", ++arguments);
}

struct Comparable {
  explicit Comparable(int v) : value(v) {}
  Comparable(const Comparable&) = delete;
  Comparable(Comparable&&) = delete;
  bool operator==(const Comparable& other) const {
    return value == other.value;
  }
  friend std::ostream& operator<<(std::ostream& out, const Comparable& value) {
    ++formatted;
    return out << value.value;
  }
  int value;
  inline static int formatted = 0;
};
struct ThrowingValue {
  bool operator==(const ThrowingValue&) const { return false; }
  friend std::ostream& operator<<(std::ostream&, const ThrowingValue&) {
    throw 1;
  }
};
struct UnprintableValue {
  int value;
  bool operator==(const UnprintableValue&) const = default;
};
struct StaticValue {
  static const int value = 7;  // No out-of-line definition should be needed.
};
enum class CheckCode { kFirst = 1, kSecond = 2 };

template <class Left, class Right>
void FailPointerCheck(Sink& sink, Left left, Right right) {
  std::ostringstream expected;
  expected << '(';
  if constexpr (std::is_null_pointer_v<Left>) {
    expected << "nullptr";
  } else {
    expected << const_cast<const void*>(
        static_cast<const volatile void*>(left));
  }
  expected << " vs. ";
  if constexpr (std::is_null_pointer_v<Right>) {
    expected << "nullptr";
  } else {
    expected << const_cast<const void*>(
        static_cast<const volatile void*>(right));
  }
  expected << ')';
  sink.expected = expected.str();
  BASE_CHECK_EQ(left, right) << "pointer addresses";
}

int main(int argc, char** argv) {
#if defined(_WIN32)
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
  auto sink = std::make_shared<Sink>();
  if (argc > 1) {
    const std::string mode(argv[1]);
    if (mode == "filtered") {
      sink->enabled = false;
      base::SetLogger(sink);
      BASE_CHECK(false);
    }
    if (mode == "missing") {
      base::SetLogger(nullptr);
      BASE_CHECK(false) << "missing sink";
    }
    if (mode == "fatal") {
      base::SetLogger(sink);
      BASE_FATAL("{}", ThrowArgument());
    }
    if (mode == "status") {
      base::StatusOr<int> error;
      (void)*error;
    }
    sink->echo = true;
    base::SetLogger(sink);
    if (mode == "comparison") {
      int left = 2, right = 4;
      BASE_CHECK_EQ(++left, ++right);
    }
    if (mode == "comparison_format") {
      BASE_CHECK_EQ(ThrowingValue{}, ThrowingValue{});
    }
    if (mode == "comparison_unprintable") {
      BASE_CHECK_EQ(UnprintableValue{1}, UnprintableValue{2});
    }
    if (mode == "comparison_enum") {
      BASE_CHECK_EQ(CheckCode::kFirst, CheckCode::kSecond);
    }
    if (mode == "stream") {
      BASE_CHECK(false) << "context=" << 42 << ' ' << std::hex << 255
                        << std::endl;
    }
    if (mode == "comparison_stream") {
      BASE_CHECK_EQ(1, 2) << "comparison context";
    }
    if (mode == "stream_format") {
      BASE_CHECK(false) << ThrowingValue{};
    }
    if (mode == "stream_argument") {
      try {
        BASE_CHECK(false) << "before argument" << ThrowArgument();
      } catch (...) {
        return 77;  // A failed check must not escape through an argument throw.
      }
    }
    if (mode == "comparison_missing") {
      base::SetLogger(nullptr);
      BASE_CHECK_EQ(1, 2) << "missing comparison sink";
    }
    if (mode == "char_pointer") {
      char left = 'L', right = 'R';  // Deliberately not C strings.
      FailPointerCheck(*sink, &left, &right);
    }
    if (mode == "signed_char_pointer") {
      signed char left = 'L', right = 'R';
      FailPointerCheck(*sink, &left, &right);
    }
    if (mode == "unsigned_char_pointer") {
      unsigned char left = 'L', right = 'R';
      FailPointerCheck(*sink, &left, &right);
    }
    if (mode == "volatile_char_pointer") {
      volatile char left = 'L', right = 'R';
      FailPointerCheck(*sink, &left, &right);
    }
    if (mode == "null_char_pointer") {
      char value = 'x';
      FailPointerCheck(*sink, static_cast<const char*>(nullptr), &value);
    }
    if (mode == "nullptr_pointer") {
      char value = 'x';
      FailPointerCheck(*sink, &value, nullptr);
    }
    if (mode == "void_pointer") {
      char left = 'L', right = 'R';
      FailPointerCheck(*sink, &left, static_cast<void*>(&right));
    }
    if (mode == "character") {
      BASE_CHECK_EQ('\n', '\0');
    }
    if (mode == "string_content") {
      BASE_CHECK_EQ("left", std::string("right"));
    }
    return 77;  // reaching this means termination failed
  }
  int evaluated = 0;
  base::SetLogger(nullptr);
  LOGE("{}", ++evaluated);
  CHECK(evaluated == 0);
  sink->enabled = false;
  base::SetLogger(sink);
  LOGE("{}", ++evaluated);
  std::atomic<int> arguments{0};
  Limited(arguments);
  Once(arguments);
  CHECK(evaluated == 0 && arguments == 0 && sink->messages.empty());
  sink->enabled = true;
  LOGI("literal {braces}");
  LOGW("value={} hex={:04x}", ++evaluated, 42);
  CHECK(evaluated == 1 && sink->messages[0] == "literal {braces}" &&
        sink->messages[1] == "value=1 hex=002a");
  base::detail::LogFormatted(*sink, base::LogLevel::Error, __FILE__, __LINE__,
                             __func__, "{",
                             base::detail::log_format::make_format_args());
  CHECK(sink->messages.back() == "Log message formatting failed");
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([&] {
      for (int n = 0; n < 1000; ++n) {
        Limited(arguments);
        Once(arguments);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(arguments == 2 && sink->messages.size() == 5);
  std::this_thread::sleep_for(std::chrono::milliseconds(1050));
  Limited(arguments);
  Once(arguments);
  CHECK(arguments == 3 && sink->messages.size() == 6);
  int checks = 0;
  BASE_CHECK(++checks == 1);
  BASE_CHECK(checks == 1);
  // CHECK comparisons always evaluate each operand once, including release.
  int left = 0, right = 0;
  BASE_CHECK_EQ(++left, ++right);
  BASE_CHECK_NE(++left, ++right + 1);
  BASE_CHECK_LT(++left, ++right + 1);
  BASE_CHECK_LE(++left, ++right);
  BASE_CHECK_GT(++left + 1, ++right);
  BASE_CHECK_GE(++left, ++right);
  CHECK(left == 6 && right == 6);

  // DCHECK comparisons evaluate each operand once in debug, neither in release.
  left = right = 0;
  BASE_DCHECK_EQ(++left, ++right);
  BASE_DCHECK_NE(++left, ++right + 1);
  BASE_DCHECK_LT(++left, ++right + 1);
  BASE_DCHECK_LE(++left, ++right);
  BASE_DCHECK_GT(++left + 1, ++right);
  BASE_DCHECK_GE(++left, ++right);
#ifndef NDEBUG
  CHECK(left == 6 && right == 6);
#else
  CHECK(left == 0 && right == 0);
#endif
  int streamed = 0;
  BASE_CHECK(true) << ++streamed;
  BASE_CHECK_EQ(1, 1) << ++streamed;
  BASE_DCHECK(true) << ++streamed;
  BASE_DCHECK_EQ(1, 1) << ++streamed;
#ifdef NDEBUG
  BASE_DCHECK(false) << ++streamed;
  BASE_DCHECK_EQ(1, 2) << ++streamed;
#endif
  CHECK(streamed == 0);
  BASE_CHECK_EQ(Comparable(7), Comparable(7));
  CHECK(Comparable::formatted == 0);  // Successful checks never format values.
  BASE_CHECK_EQ(UnprintableValue{7}, UnprintableValue{7});
  BASE_CHECK_EQ(StaticValue::value, 7);
  struct {
    unsigned value : 3;
  } bits{3};
  BASE_CHECK_EQ(bits.value, 3u);
  BASE_CHECK_EQ(std::string("abc")[1], 'b');
  BASE_CHECK_NE(&bits, nullptr);
  volatile int observed = 7;
  BASE_CHECK_EQ(observed, 7);
  if (true)
    BASE_CHECK_EQ(1, 1) << "unused";
  else
    CHECK(false);  // A comparison macro is one complete statement.
  if (false)
    BASE_CHECK(false) << "unused";
  else
    BASE_DCHECK(true) << "unused";
  base::SetLogger(nullptr);
  std::cout << "logging filtering, formatting and concurrent limits passed\n";
}
