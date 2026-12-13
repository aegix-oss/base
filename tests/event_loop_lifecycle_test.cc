#include <future>
#include <stdexcept>

#include "base/tests/test_support.h"

namespace {
std::unique_ptr<base::EventLoop> UnboundLoop() {
#if defined(BASE_TEST_WFMO)
  auto result = base::CreateEventLoop(base::EventLoopType::kWfmo);
#else
  auto result = base::CreateEventLoop();
#endif
  REQUIRE(result.ok());
  return std::move(*result);
}

void CrossThreadLifecycle() {
  for (int iteration = 0; iteration < 100; ++iteration) {
    auto loop = UnboundLoop();
    REQUIRE(!loop->IsBound() && !loop->IsOnLoopThread());
    REQUIRE(!loop->PostTask([] { REQUIRE(false); }).IsValid());
    REQUIRE(!loop->CreateTimer([] {}).ok());
    REQUIRE(!loop->RegisterExecution([] { return base::TimeDelta::Infinite(); })
                 .ok());
    REQUIRE(!loop->RunOnce(base::TimeDelta::Zero()).ok());
    loop->WakeUp();
    std::promise<void> bound, proceed;
    auto proceed_future = proceed.get_future();
    base::ScopedDelayedTask survivor;
    std::unique_ptr<base::Timer> timer;
    int calls = 0;
    bool released_on_owner = false;
    std::thread worker([&] {
      REQUIRE_OK(loop->Bind());
      REQUIRE(loop->IsOnLoopThread());
      REQUIRE(!loop->Bind().ok());
      bound.set_value();
      proceed_future.get();
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
      REQUIRE(calls == 1);
      struct Capture {
        bool& released;
        std::thread::id owner;
        ~Capture() { released = std::this_thread::get_id() == owner; }
      };
      auto capture = std::make_unique<Capture>(released_on_owner,
                                               std::this_thread::get_id());
      survivor = loop->PostDelayedTask([capture = std::move(capture)] {},
                                       base::TimeDelta::FromHours(1));
      auto created = loop->CreateTimer([] {});
      REQUIRE(created.ok());
      timer = std::move(*created);
      REQUIRE_OK(timer->SetDeadline(loop->clock().Now() +
                                    base::TimeDelta::FromHours(1)));
      REQUIRE_OK(loop->Close());
      REQUIRE(released_on_owner);
      REQUIRE(!loop->IsBound() && !loop->IsOnLoopThread());
      REQUIRE_OK(loop->Close());
    });
    bound.get_future().get();
    REQUIRE(loop->IsBound() && !loop->IsOnLoopThread());
    REQUIRE(!loop->Close().ok());
    REQUIRE(!loop->Bind().ok());
    REQUIRE(!loop->RunOnce(base::TimeDelta::Zero()).ok());
    loop->PostTask([&] {
          ++calls;
          REQUIRE(!loop->Close().ok());  // Cannot close inside active dispatch.
        })
        .Detach();
    proceed.set_value();
    worker.join();
    REQUIRE(!survivor.IsPending());
    REQUIRE(!timer->IsSet());
    REQUIRE(!timer->SetDeadline(loop->clock().Now()).ok());
    REQUIRE(!loop->PostTask([] { REQUIRE(false); }).IsValid());
    REQUIRE(!loop->Bind().ok());
    loop->WakeUp();
    loop.reset();  // Foreign-thread destruction after owner cleanup.
    survivor.Cancel();
    timer.reset();
  }
}

class FailingLoop final : public base::EventLoop {
 public:
  explicit FailingLoop(bool throws)
      : EventLoop(*base::Clock::Get()), throws_(throws) {}

  ~FailingLoop() override { CheckClosed(); }

  bool SupportsEdgeTriggered() const override { return true; }

  void WakeUp() override {}

  base::NativeHandle native_handle() const override { return {}; }

  const char* wait_mechanism() const override { return "test"; }

  int cleanups = 0;

 protected:
  base::Status Initialize() override {
    REQUIRE(IsOnLoopThread());
    REQUIRE(!PostTask([] { REQUIRE(false); }).IsValid());
    if (throws_) {
      throw std::runtime_error("injected initialization failure");
    }
    return base::InternalError("injected initialization failure");
  }

  void Uninitialize() noexcept override {
    REQUIRE(IsOnLoopThread());
    ++cleanups;
  }

  base::Status Wait(base::Timestamp) override { return base::OkStatus(); }

  base::Status AddSocketWatch(base::SocketFd,
                              uint64_t,
                              base::SocketEventMask) override {
    return base::OkStatus();
  }

  base::Status RemoveSocketWatch(base::SocketFd, uint64_t) override {
    return base::OkStatus();
  }

 private:
  bool throws_;
};

void FailedInitialization() {
  for (bool throws : {false, true}) {
    auto loop = std::make_unique<FailingLoop>(throws);
    std::thread worker([&] {
      bool caught = false;
      try {
        REQUIRE(!loop->Bind().ok());
      } catch (const std::runtime_error&) {
        caught = true;
      }
      REQUIRE(caught == throws);
      REQUIRE(loop->cleanups == 1);
      REQUIRE(!loop->IsBound());
      REQUIRE_OK(loop->Close());
      REQUIRE(!loop->Bind().ok());
    });
    worker.join();
    loop.reset();
  }
}

void UnboundDestruction() {
  auto loop = UnboundLoop();
  std::thread worker([owned = std::move(loop)]() mutable { owned.reset(); });
  worker.join();
  loop = UnboundLoop();
  REQUIRE_OK(loop->Close());
  REQUIRE(!loop->Bind().ok());
}
}  // namespace

int main() {
  UnboundDestruction();
  FailedInitialization();
  CrossThreadLifecycle();
}
