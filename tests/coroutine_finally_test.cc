#include "base/coroutine/coroutine.h"

namespace coro = base::coro;

#include "base/executor.h"
#include "base/tests/test_support.h"

void CheckCleanup(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  int cleaned = 0;
  executor.Run([&]() -> coro::Task<void> {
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
  REQUIRE(cleaned == 1000);
}

int main() {
  CheckCleanup(base::CoroutineResumeMode::kCorralFifo);
  CheckCleanup(base::CoroutineResumeMode::kBaseChained);
}
