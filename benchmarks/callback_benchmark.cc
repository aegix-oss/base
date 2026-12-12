#include <array>
#include <vector>

#include "base/event_loop.h"
#include "measurement.h"

struct Capture {
  uint64_t* calls;
  std::array<uint64_t, 64> data{};
  base::TimeDelta operator()() {
    *calls += data.back() + 1;
    return base::TimeDelta::Infinite();
  }
};
int main() {
  auto result = base::CreateEventLoop();
  if (!result.ok()) {
    return 1;
  }
  auto loop = std::move(*result);
  if (!loop->Bind().ok()) {
    return 1;
  }
  uint64_t calls = 0;
  constexpr size_t operations = 200000;
  measurement::Header();
  measurement::Run("task_post_run", sizeof(Capture), operations, [&] {
    const auto before = calls;
    for (size_t i = 0; i < operations; ++i) {
      loop->PostTask(Capture{&calls}).Detach();
      if ((i & 1023) == 1023 && !loop->RunOnce(base::TimeDelta::Zero()).ok()) {
        std::abort();
      }
    }
    if (!loop->RunOnce(base::TimeDelta::Zero()).ok()) {
      std::abort();
    }
    return calls - before;
  });
  measurement::Run("timer_create", sizeof(Capture), operations, [&] {
    for (size_t i = 0; i < operations; ++i) {
      auto timer = loop->CreateTimer(Capture{&calls});
      if (!timer.ok()) {
        std::abort();
      }
    }
    return operations;
  });
  auto timer_result = loop->CreateTimer(Capture{&calls});
  if (!timer_result.ok()) {
    (void)loop->Close();
    return 2;
  }
  auto timer = std::move(*timer_result);
  measurement::Run("timer_rearm", sizeof(Capture), operations, [&] {
    for (size_t i = 0; i < operations; ++i) {
      if (!timer->SetDeadline(base::Timestamp::FromMicroseconds(123456 + i))
               .ok()) {
        std::abort();
      }
      timer->Cancel();
    }
    return operations;
  });
  measurement::Run("execution_register", sizeof(Capture), operations, [&] {
    for (size_t i = 0; i < operations; ++i) {
      auto id = loop->RegisterExecution(Capture{&calls});
      if (!id.ok() || !loop->UnregisterExecution(*id)) {
        std::abort();
      }
    }
    return operations;
  });
  auto id = loop->RegisterExecution(Capture{&calls});
  if (!id.ok()) {
    timer.reset();
    (void)loop->Close();
    return 3;
  }
  measurement::Run("execution_run", sizeof(Capture), operations, [&] {
    const auto before = calls;
    for (size_t i = 0; i < operations; ++i) {
      if (!loop->RunOnce(base::TimeDelta::Zero()).ok()) {
        std::abort();
      }
    }
    return calls - before;
  });
  loop->UnregisterExecution(*id);
  timer.reset();
  return loop->Close().ok() ? 0 : 4;
}
