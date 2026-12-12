#include "base/coroutine/coroutine.h"

namespace coro = base::coro;

#include "base/executor.h"
#include "base/tests/test_support.h"

int main() {
  base::Executor executor;
  int cleaned = 0;
  executor.Spawn([&]() -> coro::Task<void> {
    for (int i = 0; i < 1000; ++i) {
      co_await coro::try_([&]() -> coro::Task<void> {
        co_await executor.Yield();
      }).finally([&]() -> coro::Task<void> {
        co_await executor.Yield();
        ++cleaned;
      });
    }
    executor.Stop();
  });
  executor.Start(true);
  REQUIRE(cleaned == 1000);
}
