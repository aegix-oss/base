#include "base/tests/test_support.h"

#include <pthread.h>
#include <signal.h>

#include <thread>

#include "absl/time/clock.h"

namespace {
volatile sig_atomic_t interrupted = 0;
void OnSignal(int) {
  interrupted = 1;
}

void WaitTransitions() {
  auto loop = NewLoop();
  for (int i = 0; i < 32; ++i) {
    // Wake before a long native timer expires, then replace it with an
    // indefinite wait. Neither the old arm nor a zero poll may lose the wake.
    std::thread first([&] {
      SleepFor(base::TimeDelta::FromMilliseconds(1));
      loop->WakeUp();
    });
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromHours(1)));
    first.join();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    std::thread second([&] {
      SleepFor(base::TimeDelta::FromMilliseconds(1));
      loop->WakeUp();
    });
    REQUIRE_OK(loop->RunOnce());
    second.join();

    bool fired = false;
    auto timer = loop->CreateTimer([&] { fired = true; });
    REQUIRE(timer.ok());
    const auto due =
        loop->clock().Now() + base::TimeDelta::FromMicroseconds(100);
    REQUIRE_OK((*timer)->SetDeadline(due));
    while (!fired) {
      REQUIRE_OK(loop->RunOnce());
    }
    REQUIRE(loop->clock().Now() >= due);
  }
}

void InterruptedWait() {
  struct sigaction action{}, previous{};
  action.sa_handler = OnSignal;
  sigemptyset(&action.sa_mask);
  REQUIRE(sigaction(SIGUSR1, &action, &previous) == 0);
  auto loop = NewLoop();
  const auto owner = pthread_self();
  bool fired = false;
  auto timer = loop->CreateTimer([&] { fired = true; });
  REQUIRE(timer.ok());
  REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now() +
                                   base::TimeDelta::FromHours(1)));
  std::thread producer([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(2));
    REQUIRE(pthread_kill(owner, SIGUSR1) == 0);
    SleepFor(base::TimeDelta::FromMilliseconds(2));
    loop->PostTask([&] {
          (*timer)->Cancel();
          REQUIRE_OK((*timer)->SetDeadline(
              loop->clock().Now() + base::TimeDelta::FromMicroseconds(100)));
        })
        .Detach();
  });
  while (!fired) {
    REQUIRE_OK(loop->RunOnce());
  }
  producer.join();
  REQUIRE(interrupted);
  REQUIRE(sigaction(SIGUSR1, &previous, nullptr) == 0);
}
}  // namespace

int main() {
  WaitTransitions();
  InterruptedWait();
}
