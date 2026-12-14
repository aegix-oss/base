#include "base/examples/support.h"
#include "base/tests/test_support.h"

#include <winternl.h>
#include <array>
#include <thread>
#include <vector>

namespace {
struct Completion {
  base::NativeCompletion native;
  bool delivered = false;
  std::thread::id owner = std::this_thread::get_id();
};

void OnCompletion(base::NativeCompletionEvent* event) {
  auto* completion = reinterpret_cast<Completion*>(event->lpOverlapped);
  REQUIRE(std::this_thread::get_id() == completion->owner);
  completion->delivered = true;
}

// Interrupt a finite timer-backed wait with native work, leaving its OS timer
// potentially armed. The completion must remain alive until it is dequeued.
void InterruptWithCompletion(base::EventLoop& loop) {
  Completion completion;
  completion.native.callback = OnCompletion;
  REQUIRE_OK(NativeLoop(loop).Submit(completion.native));
  RunUntil(loop, [&] { return completion.delivered; });
}

void FiniteWaitWithoutTasks() {
  for (int i = 0; i < 20; ++i) {
    auto loop = NewLoop();
    if (i % 2) {
      REQUIRE(loop->native_handle() != nullptr);
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    }
    const auto started = loop->clock().Now();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMicroseconds(200)));
    REQUIRE(loop->clock().Now() >=
            started + base::TimeDelta::FromMicroseconds(200));
  }
}

void NativeSubmissionDuringTaskWait() {
  for (int i = 0; i < 40; ++i) {
    auto loop = NewLoop();
    int tasks = 0;
    Completion completion;
    completion.native.callback = OnCompletion;
    const auto started = loop->clock().Now();
    std::thread producer([&] {
      Sleep(1);
      loop->PostTask([&] { ++tasks; }).Detach();
      if (i % 2) {
        REQUIRE_OK(NativeLoop(*loop).Submit(completion.native));
      } else {
        // The first native completion must interrupt a task wait
        // just as Submit does, without losing the preceding task wake.
        REQUIRE(PostQueuedCompletionStatus(loop->native_handle(), 0, 0,
                                           &completion.native.overlapped));
      }
    });
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromSeconds(1)));
    producer.join();
    REQUIRE(loop->clock().Now() - started <
            base::TimeDelta::FromMilliseconds(500));
    RunUntil(*loop, [&] { return completion.delivered && tasks == 1; });

    // A wake coalesced before the completion must not suppress future posts.
    std::thread next([&] {
      Sleep(1);
      loop->PostTask([&] { ++tasks; }).Detach();
    });
    RunUntil(*loop, [&] { return tasks == 2; });
    next.join();
  }
}

void NativeCallbackPostOrdering() {
  struct PostingCompletion {
    base::NativeCompletion native;
    base::EventLoop* loop;
    std::vector<int> order;
    bool owner_first;
  };
  for (bool owner_first : {false, true}) {
    auto loop = NewLoop();
    PostingCompletion completion{{}, loop.get(), {}, owner_first};
    completion.native.callback = [](base::NativeCompletionEvent* event) {
      auto* entry = reinterpret_cast<PostingCompletion*>(event->lpOverlapped);
      auto owner_post = [&] {
        entry->loop->PostTask([entry] { entry->order.push_back(1); }).Detach();
      };
      if (entry->owner_first) {
        owner_post();
      }
      std::thread producer([&] {
        entry->loop->PostTask([entry] { entry->order.push_back(2); }).Detach();
      });
      producer.join();
      if (!entry->owner_first) {
        owner_post();
      }
    };
    REQUIRE_OK(NativeLoop(*loop).Submit(completion.native));
    REQUIRE_OK(loop->RunOnce());
    // Native callback posts retain the next-turn boundary. A producer handoff
    // must not overtake an owner post or bypass their shared sequence ordering.
    REQUIRE(completion.order.empty());
    RunUntil(*loop, [&] { return completion.order.size() == 2; });
    const std::vector<int> expected =
        owner_first ? std::vector<int>{1, 2} : std::vector<int>{2, 1};
    REQUIRE(completion.order == expected);
  }
}

void SingleCompletionPoll() {
  auto loop = NewLoop();
  for (int i = 0; i < 20; ++i) {
    Completion completion;
    completion.native.callback = OnCompletion;
    REQUIRE_OK(NativeLoop(*loop).Submit(completion.native));
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    REQUIRE(completion.delivered);
    // The remainder query can time out after the first successful dequeue.
    // Only entries returned by a successful query may be dispatched.
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
}

void FirstNativeSubmissionFromTask() {
  for (bool expose_handle : {false, true}) {
    auto loop = NewLoop();
    Completion completion;
    completion.native.callback = OnCompletion;
    // First exercise task-only turns, then introduce native work from inside
    // a callback. RunOnce must recheck native admission after running tasks.
    int tasks = 0;
    for (int i = 0; i < 3; ++i) {
      loop->PostTask([&] { ++tasks; }).Detach();
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    }
    loop->PostTask([&] {
      ++tasks;
      if (expose_handle) {
        REQUIRE(PostQueuedCompletionStatus(loop->native_handle(), 0, 0,
                                           &completion.native.overlapped));
      } else {
        REQUIRE_OK(NativeLoop(*loop).Submit(completion.native));
      }
    }).Detach();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    REQUIRE(tasks == 4);
    REQUIRE(completion.delivered);
  }
}

void TaskOnlyWakeAfterSkippedPolls() {
  auto loop = NewLoop();
  int tasks = 0;
  std::thread first([&] {
    loop->PostTask([&] { ++tasks; }).Detach();
  });
  first.join();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(tasks == 1);
  loop->PostTask([&] { ++tasks; }).Detach();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(tasks == 2);
  // No ordinary work remains: consume any wake left by task-only turns.
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  std::thread next([&] {
    Sleep(10);
    loop->PostTask([&] { ++tasks; }).Detach();
  });
  const auto started = loop->clock().Now();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromSeconds(1)));
  next.join();
  REQUIRE(tasks == 3);
  REQUIRE(loop->clock().Now() - started <
          base::TimeDelta::FromMilliseconds(500));
}

void NativeSubmissionWithArmedTimer() {
  for (int i = 0; i < 20; ++i) {
    auto loop = NewLoop();
    auto due = loop->clock().Now() + base::TimeDelta::FromHours(1);
    int fired = 0;
    auto timer = loop->CreateTimer([&] {
      REQUIRE(loop->clock().Now() >= due);
      ++fired;
    });
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(due));
    loop->WakeUp();
    REQUIRE_OK(loop->RunOnce());
    InterruptWithCompletion(*loop);
    due = loop->clock().Now() + base::TimeDelta::FromMicroseconds(200);
    REQUIRE_OK((*timer)->SetDeadline(due));
    RunUntil(*loop, [&] { return fired == 1; });
    (*timer)->Cancel();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    REQUIRE(fired == 1);
  }
}

void RearmCancelAndPoll() {
  auto loop = NewLoop();
  auto due = base::Timestamp::Zero();
  int fired = 0;
  auto result = loop->CreateTimer([&] {
    REQUIRE(loop->IsOnLoopThread());
    REQUIRE(loop->clock().Now() >= due);
    ++fired;
  });
  REQUIRE(result.ok());
  auto timer = std::move(*result);
  for (int i = 0; i < 40; ++i) {
    // Replace an outstanding long wait with a short deadline.
    due = loop->clock().Now() + base::TimeDelta::FromHours(1);
    REQUIRE_OK(timer->SetDeadline(due));
    InterruptWithCompletion(*loop);
    const int before = fired;
    due = loop->clock().Now() + base::TimeDelta::FromMicroseconds(200);
    REQUIRE_OK(timer->SetDeadline(due));
    RunUntil(*loop, [&] { return fired == before + 1; });

    // Move a still-set deadline later. A notification from the old arm must
    // never bypass the common scheduler's deadline/generation checks.
    due = loop->clock().Now() + base::TimeDelta::FromMilliseconds(2);
    REQUIRE_OK(timer->SetDeadline(due));
    InterruptWithCompletion(*loop);
    const int before_later = fired;
    due = loop->clock().Now() + base::TimeDelta::FromMilliseconds(4);
    REQUIRE_OK(timer->SetDeadline(due));
    RunUntil(*loop, [&] { return fired == before_later + 1; });

    due = loop->clock().Now() + base::TimeDelta::FromMilliseconds(1);
    REQUIRE_OK(timer->SetDeadline(due));
    InterruptWithCompletion(*loop);
    timer->Cancel();
    const int after_cancel = fired;
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    bool task_done = false;
    loop->PostDelayedTask([&] { task_done = true; },
                          base::TimeDelta::FromMilliseconds(2))
        .Detach();
    RunUntil(*loop, [&] { return task_done; });
    REQUIRE(fired == after_cancel);

    // An unset timer and an infinite wait must still accept producer wakeups.
    std::thread producer([&] { loop->PostTask([] {}).Detach(); });
    REQUIRE_OK(loop->RunOnce());
    producer.join();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
}

void DestroyWithPendingNotification() {
  for (int i = 0; i < 40; ++i) {
    auto loop = NewLoop();
    auto timer = loop->CreateTimer([&] { REQUIRE(loop->IsOnLoopThread()); });
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now() +
                                     base::TimeDelta::FromMicroseconds(100)));
    InterruptWithCompletion(*loop);
    // Do not drive the loop while the kernel may publish a timer completion.
    Sleep(2);
    loop.reset();
    REQUIRE(!(*timer)->IsSet());
  }
}

struct BurstCompletion {
  base::NativeCompletion native;
  size_t index = 0;
  size_t* next = nullptr;
  std::thread::id owner = std::this_thread::get_id();
  static void Dispatch(base::NativeCompletionEvent* event) {
    auto* self = reinterpret_cast<BurstCompletion*>(event->lpOverlapped);
    REQUIRE(std::this_thread::get_id() == self->owner);
    REQUIRE(*self->next == self->index);
    REQUIRE(event->dwNumberOfBytesTransferred == self->index);
    ++*self->next;
  }
};

void CompletionBurstWithTasks() {
  auto loop = NewLoop();
  // Exceed a native batch without depending on its implementation capacity.
  // Stable nodes remain alive until every borrowed completion has returned.
  std::array<BurstCompletion, 257> completions;
  size_t delivered = 0;
  for (size_t i = 0; i < completions.size(); ++i) {
    auto& completion = completions[i];
    completion.native.callback = BurstCompletion::Dispatch;
    completion.index = i;
    completion.next = &delivered;
    REQUIRE_OK(
        NativeLoop(*loop).Submit(completion.native, static_cast<uint32_t>(i)));
  }
  bool ordinary = false;
  bool delayed = false;
  loop->PostTask([&] { ordinary = true; }).Detach();
  loop->PostDelayedTask([&] { delayed = true; },
                        base::TimeDelta::FromMicroseconds(200))
      .Detach();
  RunUntil(*loop, [&] {
    return delivered == completions.size() && ordinary && delayed;
  });
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(delivered == completions.size());
}

struct RemoveWatch {
  base::NativeCompletion completion;
  base::EventLoop* loop = nullptr;
  base::SocketFd fd = base::kInvalidSocketFd;
  bool done = false;
  static void Dispatch(base::NativeCompletionEvent* event) {
    auto* self = reinterpret_cast<RemoveWatch*>(event->lpOverlapped);
    REQUIRE_OK(self->loop->UnregisterSocket(self->fd));
    self->done = true;
  }
};

class Readiness : public base::SocketEventListener {
 public:
  void OnSocketEvent(base::EventLoop* loop,
                     base::SocketFd fd,
                     base::SocketEventMask events) override {
    REQUIRE(!forbidden && loop->IsOnLoopThread());
    REQUIRE(events & base::kSocketEventReadable);
    char value;
    while (recv(fd, &value, 1, 0) == 1) {
      REQUIRE(value == 'x');
      ++received;
    }
    REQUIRE(base::examples::WouldBlock());
  }
  bool forbidden = false;
  int received = 0;
};

void ReadinessCancellationLifetime() {
  base::examples::Network network;
  base::examples::UdpSocket sender, receiver;
  auto loop = NewLoop();
  DWORD warm_handles = 0;
  for (int i = 0; i < 200; ++i) {
    Readiness old;
    old.forbidden = true;
    REQUIRE_OK(
        loop->RegisterSocket(receiver.fd, base::kSocketEventReadable, &old));
    RemoveWatch remove;
    remove.completion.callback = RemoveWatch::Dispatch;
    remove.loop = loop.get();
    remove.fd = receiver.fd;
    if (i % 2 == 0) {
      // Queue removal first so it can retire a readiness node whose completion
      // is later in the same native batch. ASan checks the borrowed CQE
      // pointer.
      REQUIRE_OK(NativeLoop(*loop).Submit(remove.completion));
    }
    REQUIRE(sendto(sender.fd, "x", 1, 0,
                   reinterpret_cast<sockaddr*>(&receiver.address),
                   sizeof(receiver.address)) == 1);
    Sleep(1);
    if (i % 2 == 0) {
      RunUntil(*loop, [&] { return remove.done; });
    } else {
      // Retract an association/queued packet without consuming it first.
      REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
    }
    Readiness replacement;
    REQUIRE_OK(loop->RegisterSocket(receiver.fd, base::kSocketEventReadable,
                                    &replacement));
    RunUntil(*loop, [&] { return replacement.received == 1; });
    REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    if (i == 0) {
      REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &warm_handles));
    }
  }
  DWORD final_handles = 0;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &final_handles));
  // Allow a small runtime fluctuation; a leaked event/packet per iteration
  // would exceed this bound by hundreds of handles.
  REQUIRE(final_handles <= warm_handles + 4);
}

void ReadinessWaitTransitions() {
  base::examples::Network network;
  base::examples::UdpSocket sender, receiver;
  auto loop = NewLoop();
  Readiness listener;
  REQUIRE_OK(
      loop->RegisterSocket(receiver.fd, base::kSocketEventReadable, &listener));
  auto due = base::Timestamp::Infinite();
  int fired = 0;
  auto timer = loop->CreateTimer([&] {
    REQUIRE(loop->IsOnLoopThread() && loop->clock().Now() >= due);
    ++fired;
  });
  REQUIRE(timer.ok());
  const auto receive_one = [&] {
    const int expected = listener.received + 1;
    REQUIRE(sendto(sender.fd, "x", 1, 0,
                   reinterpret_cast<sockaddr*>(&receiver.address),
                   sizeof(receiver.address)) == 1);
    RunUntil(*loop, [&] { return listener.received == expected; });
  };
  for (int iteration = 0; iteration < 20; ++iteration) {
    due = loop->clock().Now() + base::TimeDelta::FromHours(1);
    REQUIRE_OK((*timer)->SetDeadline(due));
    receive_one();
    // Recent readiness may take the bounded fast dequeue. Native work must
    // still drain across batches, and a previous timer arm must remain safe.
    std::array<BurstCompletion, 257> completions;
    size_t delivered = 0;
    for (size_t i = 0; i < completions.size(); ++i) {
      auto& completion = completions[i];
      completion.native.callback = BurstCompletion::Dispatch;
      completion.index = i;
      completion.next = &delivered;
      REQUIRE_OK(NativeLoop(*loop).Submit(completion.native,
                                          static_cast<uint32_t>(i)));
    }
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(10)));
    REQUIRE(delivered > 0);
    const int before = fired;
    due = loop->clock().Now() + base::TimeDelta::FromMicroseconds(200);
    REQUIRE_OK((*timer)->SetDeadline(due));
    RunUntil(*loop, [&] {
      return delivered == completions.size() && fired == before + 1;
    });

    due = loop->clock().Now() + base::TimeDelta::FromHours(1);
    REQUIRE_OK((*timer)->SetDeadline(due));
    receive_one();
    (*timer)->Cancel();
    bool delayed = false;
    loop->PostDelayedTask([&] { delayed = true; },
                          base::TimeDelta::FromMicroseconds(200))
        .Detach();
    RunUntil(*loop, [&] { return delayed; });
    REQUIRE(fired == before + 1);

    // Switch from a socket-driven turn to an empty finite wait on another loop.
    // Activity is per loop, and infinite waits still accept producer wakeups.
    receive_one();
    auto idle = NewLoop();
    const auto started = idle->clock().Now();
    REQUIRE_OK(idle->RunOnce(base::TimeDelta::FromMicroseconds(200)));
    REQUIRE(idle->clock().Now() >=
            started + base::TimeDelta::FromMicroseconds(200));
    bool posted = false;
    std::thread producer(
        [&] { loop->PostTask([&] { posted = true; }).Detach(); });
    REQUIRE_OK(loop->RunOnce());
    producer.join();
    RunUntil(*loop, [&] { return posted; });
  }
  REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
  listener.forbidden = true;
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
}

struct DetailedCompletion {
  base::NativeCompletion native;
  NTSTATUS expected_status = 0;
  bool delivered = false;
  static void Dispatch(base::NativeCompletionEvent* event) {
    auto* self = reinterpret_cast<DetailedCompletion*>(event->lpOverlapped);
    REQUIRE(!self->delivered);
    REQUIRE(event->lpCompletionKey == 0x55AA);
    REQUIRE(static_cast<NTSTATUS>(event->Internal) == self->expected_status);
    REQUIRE(event->dwNumberOfBytesTransferred == 0x12345);
    self->delivered = true;
  }
};

void NativeFieldsAfterReadiness() {
  using Create = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
  using Associate = NTSTATUS(NTAPI*)(HANDLE, HANDLE, HANDLE, PVOID, PVOID,
                                     NTSTATUS, ULONG_PTR, PBOOLEAN);
  const auto module = GetModuleHandleW(L"ntdll.dll");
  const auto create = reinterpret_cast<Create>(
      GetProcAddress(module, "NtCreateWaitCompletionPacket"));
  const auto associate = reinterpret_cast<Associate>(
      GetProcAddress(module, "NtAssociateWaitCompletionPacket"));
  REQUIRE(create && associate);
  base::examples::Network network;
  base::examples::UdpSocket sender, receiver;
  auto loop = NewLoop();
  Readiness listener;
  REQUIRE_OK(
      loop->RegisterSocket(receiver.fd, base::kSocketEventReadable, &listener));
  for (int i = 0; i < 20; ++i) {
    const int expected = listener.received + 1;
    REQUIRE(sendto(sender.fd, "x", 1, 0,
                   reinterpret_cast<sockaddr*>(&receiver.address),
                   sizeof(receiver.address)) == 1);
    RunUntil(*loop, [&] { return listener.received == expected; });
    DetailedCompletion completion;
    completion.native.callback = DetailedCompletion::Dispatch;
    // A wait packet carries its own status; the opaque context need not have
    // been filled by a Winsock overlapped operation. Never read status from it.
    completion.native.overlapped.Internal = 0xDEADBEEF;
    completion.expected_status =
        i % 2 == 0 ? 0 : static_cast<NTSTATUS>(0xC0000120L);
    const HANDLE event = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    REQUIRE(event != nullptr);
    HANDLE packet = nullptr;
    REQUIRE(create(&packet, MAXIMUM_ALLOWED, nullptr) >= 0);
    REQUIRE(associate(packet, loop->native_handle(), event,
                      reinterpret_cast<PVOID>(uintptr_t{0x55AA}),
                      &completion.native.overlapped, completion.expected_status,
                      0x12345, nullptr) >= 0);
    RunUntil(*loop, [&] { return completion.delivered; });
    REQUIRE(CloseHandle(packet));
    REQUIRE(CloseHandle(event));
  }
  REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
}
}  // namespace

int main() {
  FiniteWaitWithoutTasks();
  NativeSubmissionDuringTaskWait();
  NativeCallbackPostOrdering();
  SingleCompletionPoll();
  FirstNativeSubmissionFromTask();
  TaskOnlyWakeAfterSkippedPolls();
  NativeSubmissionWithArmedTimer();
  RearmCancelAndPoll();
  DestroyWithPendingNotification();
  CompletionBurstWithTasks();
  ReadinessCancellationLifetime();
  ReadinessWaitTransitions();
  NativeFieldsAfterReadiness();
}
