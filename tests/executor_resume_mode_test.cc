#include "base/executor.h"
#include "base/tests/test_support.h"

using Mode = base::CoroutineResumeMode;

void CheckRun(base::Executor& executor) {
  bool ran = false;
  executor.Run([&] {
    REQUIRE(base::Executor::Current() == &executor);
    ran = true;
    executor.Stop();
  });
  REQUIRE(ran);
}

void Reject(Mode mode) {
  try {
    base::Executor invalid("invalid", mode);
    REQUIRE(false);
  } catch (const std::invalid_argument&) {
  }
}

int main() {
  base::Executor legacy, named("named"), fifo("", Mode::kCorralFifo);
  CheckRun(legacy);
  CheckRun(named);
  CheckRun(fifo);
  Reject(static_cast<Mode>(255));
#if BASE_ENABLE_COROUTINES
  base::Executor chained("", Mode::kBaseChained);
  CheckRun(chained);
#else
  Reject(Mode::kBaseChained);
#endif
}
