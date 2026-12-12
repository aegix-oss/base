#ifndef BASE_WFMO_EVENT_LOOP_H_
#define BASE_WFMO_EVENT_LOOP_H_

#include <windows.h>
#include <winsock2.h>

#include <array>
#include <atomic>

#include "base/event_loop.h"

namespace base {
// Direct Windows readiness backend. A high-resolution one-shot timer supplies
// finite deadlines; WFMO itself only polls or waits indefinitely. No forwarding
// thread, IOCP wait-packet association, periodic tick or busy spin is used.
// This backend has no native completion port: adapters requiring overlapped
// completion dispatch (including a future MsQuic adapter) must select IOCP.
class WfmoEventLoop final : public EventLoop {
 protected:
  explicit WfmoEventLoop(const Clock& clock);

 public:
  // Two of the 64 wait slots belong to the wake event and shared deadline
  // timer.
  static constexpr size_t kMaxSockets = MAXIMUM_WAIT_OBJECTS - 2;
  ~WfmoEventLoop() override;
  NativeHandle native_handle() const override;
  const char* wait_mechanism() const override;
  bool SupportsEdgeTriggered() const override { return true; }
  void WakeUp() override;

 private:
  friend base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(
      EventLoopType,
      const Clock&);
  base::Status Initialize() override;
  void Uninitialize() noexcept override;
  base::Status Wait(Timestamp deadline) override;
  base::Status AddSocketWatch(SocketFd fd,
                              uint64_t id,
                              SocketEventMask events) override;
  base::Status RemoveSocketWatch(SocketFd fd, uint64_t id) override;
  // Rebuild only after registration changes. Successful socket dispatch rotates
  // the cached socket entries so a permanently ready low index cannot starve
  // its peers. Socket handles precede the two control handles; task/timer
  // progress is guaranteed by the common scheduler on every turn. User
  // callbacks run later, outside this handle snapshot.
  void RebuildWaitHandles();
  base::Status DispatchWaitResult(DWORD result);

  struct SocketWatch {
    ~SocketWatch();
    SocketFd fd;
    uint64_t id;
    WSAEVENT event = WSA_INVALID_EVENT;
    bool failed = false;
  };
  HANDLE wake_ = nullptr;
  HANDLE timer_ = nullptr;
  std::atomic<bool> wake_pending_{false};
  Timestamp armed_deadline_ = Timestamp::Infinite();
  base::flat_hash_map<SocketFd, std::unique_ptr<SocketWatch>> socket_watches_;
  std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> handles_{};
  std::array<SocketWatch*, MAXIMUM_WAIT_OBJECTS> watches_{};
  DWORD wait_count_ = 2;
  bool handles_dirty_ = true;
  // Saturated at two consecutive socket-ready waits. Sparse readiness should
  // not add a speculative empty query to an otherwise blocking timer wait.
  uint8_t socket_ready_streak_ = 0;
};
}  // namespace base
#endif  // BASE_WFMO_EVENT_LOOP_H_
